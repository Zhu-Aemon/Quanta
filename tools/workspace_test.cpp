#include <algorithm>
#include <atomic>
#include <chrono>
#include <clocale>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <map>
#include <mutex>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_set>

// Windows 本地 IPython 用 --simple-prompt 才能让 ConPTY 下行内图正常随输出滚动。
#ifdef _WIN32
constexpr bool kIpythonSimplePrompt = true;
#else
constexpr bool kIpythonSimplePrompt = false;
#endif

#include "core/file.h"
#include "core/frame_pacer.h"
#include "core/ipython_bridge.h"
#include "core/json.h"
#include "core/launch_config.h"
#include "core/paths.h"
#include "core/shell.h"
#include "platform/app_host.h"
#include "platform/pdf.h"
#include "platform/exec.h"
#include "platform/file_ops.h"
#include "platform/font_provider.h"
#include "platform/path_alias.h"
#include "platform/process.h"
#include "platform/remote/remote_host.h"
#include "platform/remote/ssh_askpass.h"
#include "platform/remote/ssh_config.h"
#include "platform/shell.h"
#include "platform/subprocess.h"
#include "platform/surface_host.h"
#ifndef _WIN32
#include <arpa/inet.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <poll.h>
#include <signal.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>
#endif
#include "platform/tcp.h"
#include "ui/cairo_painter.h"
#include "ui/themes/themes.h"
#include "ui/workspace.h"
#include "ui/workspace_internal.h"
#if !defined(_WIN32) && !defined(__APPLE__)
#include "platform/x11/x11_surface.h"
#endif

namespace {
namespace fs = std::filesystem;
int g_failed = 0;

void check(bool ok, const char* what) {
  std::printf("%s %s\n", ok ? "PASS" : "FAIL", what);
  if (!ok) ++g_failed;
}

/// 外部工具缺失时跳过相关用例，而不是把环境缺件报成产品缺陷（CI runner 不一定装了 gdb）。
bool tool_available(std::string_view command) {
  static std::mutex mu;
  static std::map<std::string, bool> cache;
  std::lock_guard<std::mutex> lock(mu);
  const std::string key(command);
  const auto it = cache.find(key);
  if (it != cache.end()) return it->second;
  const bool ok = platform::exec(key + " --version").code == 0;
  cache[key] = ok;
  return ok;
}

bool gdb_available() { return tool_available(std::string(core::shell::kGdb)); }
bool python_available() { return tool_available(std::string(core::shell::kPython)); }

/// QUANTA_TEST_PYTHON 可能是 PATH 里的裸命令，也可能是相对/绝对路径；
/// 只有带路径分隔符时才绝对化，裸命令名保留给 PATH 解析。
std::string test_python_command() {
  const char* configured = std::getenv("QUANTA_TEST_PYTHON");
  if (!configured || !*configured) return {};
  const std::string value = configured;
  if (value.find('/') == std::string::npos && value.find('\\') == std::string::npos)
    return value;
  return core::from_path(fs::absolute(core::to_path(value)).lexically_normal());
}

// Windows 的 _putenv_s 传空串等于删除，POSIX 上必须显式 unsetenv，否则空值会照样生效
void set_env(const char* name, const char* value) {
#ifdef _WIN32
  _putenv_s(name, value);
#else
  if (value && *value)
    ::setenv(name, value, 1);
  else
    ::unsetenv(name);
#endif
}

struct TempDir {
  fs::path path;
#ifdef _WIN32
  TempDir() {
    const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
    path = fs::temp_directory_path() / ("quanta-workspace-test-" + std::to_string(stamp));
    fs::create_directories(path);
  }
#else
  TempDir() {
    const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
    path = fs::temp_directory_path() /
           ("quanta-workspace-test-" + std::to_string(static_cast<long>(::getpid())) + "-" +
            std::to_string(stamp));
    fs::create_directories(path);
  }
#endif
  ~TempDir() {
    std::error_code ec;
    fs::remove_all(path, ec);
  }
};

void write_file(const fs::path& path, const std::string& text) {
  fs::create_directories(path.parent_path());
  std::ofstream out(path, std::ios::binary | std::ios::trunc);
  out << text;
}

void write_external(const fs::path& path, const std::string& text) {
  write_file(path, text);
  std::error_code ec;
  fs::last_write_time(path, fs::last_write_time(path, ec) + std::chrono::seconds(2), ec);
}

bool running_ci() {
  const char* v = std::getenv("CI");
  return v && *v && std::string(v) != "0";
}

std::string read_file(const fs::path& path) {
  std::ifstream in(path, std::ios::binary);
  return std::string(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
}

void save(ui::Workspace& workspace) {
  ui::KeyEvent event;
  event.ctrl = true;
  event.code = 's';
  workspace.key(event);
}

class MemoryClipboard : public ui::Clipboard {
 public:
  std::string get() override { return value; }
  void set(std::string_view text) override { value = text; }
  std::string value;
};

class ToastPainter : public ui::Painter {
 public:
  int width() const override { return 1280; }
  int height() const override { return 860; }
  void save() override {}
  void restore() override {}
  void clip(ui::Rect) override {}
  void fill(ui::Rect, ui::Color) override {}
  void frame(ui::Rect, ui::Color, double) override {}
  void image(ui::Rect, const unsigned char*, int, int) override {}
  void text(double, double, std::string_view text, ui::Color) override {
    texts.emplace_back(text);
  }
  double text_width(std::string_view text) const override { return text.size() * 8.0; }
  void icon(double, double, std::string_view, double, ui::Color) override {}
  double icon_width(std::string_view, double size) const override { return size; }
  double advance() const override { return 8; }
  double line_height() const override { return 20; }
  double ascent() const override { return 15; }
  std::vector<std::string> texts;
};

class PositionPainter : public ToastPainter {
 public:
  struct Entry {
    double x = 0;
    double baseline = 0;
    std::string text;
    bool bold = false;
  };
  void text(double x, double baseline, std::string_view text, ui::Color color) override {
    entries.push_back({x, baseline, std::string(text)});
    ToastPainter::text(x, baseline, text, color);
  }
  void text_styled(double x, double baseline, std::string_view text, ui::Color color, bool bold,
                   bool italic) override {
    entries.push_back({x, baseline, std::string(text), bold});
    ToastPainter::text(x, baseline, text, color);
    (void)italic;
  }
  void icon(double x, double baseline, std::string_view glyph, double size, ui::Color) override {
    entries.push_back({x, baseline, std::string(glyph)});
  }
  std::vector<Entry> entries;
};

/// 不按宽度折行截断，测试可以断言完整通知文本（默认 ToastPainter 按字节折行并截断）。
class WideToastPainter : public ToastPainter {
 public:
  double text_width(std::string_view text) const override {
    return static_cast<double>(text.size()) * 0.1;
  }
};

bool click_python_activity(ui::Workspace& ws) {
  PositionPainter p;
  ws.draw(p);
  for (const auto& e : p.entries) {
    if (e.text != "\uf1dc") continue;
    // 活动栏图标固定 46px 行高：调试图标（第 4 个）下方一格就是 Python/IPython 图标。
    const double cy = e.baseline + 46.0;
    ws.mouse_down(e.x + 4, cy, false);
    ws.mouse_up(e.x + 4, cy);
    return true;
  }
  return false;
}

bool painter_has_text(const PositionPainter& painter, const std::string& needle) {
  for (const auto& entry : painter.entries)
    if (entry.text.find(needle) != std::string::npos) return true;
  return false;
}

bool painter_has_exact(const PositionPainter& painter, const std::string& text) {
  for (const auto& entry : painter.entries)
    if (entry.text == text) return true;
  return false;
}

class ScriptedTransport : public core::LspTransport {
 public:
  bool start(const std::string& command_value, const std::string& cwd_value) override {
    ++starts;
    command = command_value;
    cwd = cwd_value;
    alive_ = true;
    return true;
  }
  void write(std::string_view data) override { outgoing += data; }
  std::string read_available() override {
    std::string data = std::move(incoming);
    incoming.clear();
    return data;
  }
  int fd() const override { return -1; }
  bool alive() const override { return alive_; }
  void stop() override { alive_ = false; }
  int starts = 0;
  bool alive_ = false;
  std::string outgoing;
  std::string incoming;
  std::string command;
  std::string cwd;
};

struct ScriptedDapRequest {
  int seq = 0;
  std::string command;
  core::Json arguments;
};

std::vector<ScriptedDapRequest> dap_requests(const std::string& stream) {
  std::vector<ScriptedDapRequest> out;
  size_t pos = 0;
  while (pos < stream.size()) {
    const size_t head_end = stream.find("\r\n\r\n", pos);
    if (head_end == std::string::npos) break;
    const size_t colon = stream.find(':', pos);
    if (colon == std::string::npos || colon > head_end) break;
    size_t length = 0;
    try {
      length = static_cast<size_t>(std::stoul(stream.substr(colon + 1, head_end - colon - 1)));
    } catch (...) {
      break;
    }
    const size_t body_start = head_end + 4;
    if (stream.size() < body_start + length) break;
    const std::string body = stream.substr(body_start, length);
    pos = body_start + length;
    std::string err;
    const core::Json message = core::Json::parse(body, &err);
    if (!err.empty() || !message.is_object()) continue;
    const core::Json* type = message.find("type");
    if (!type || !type->is_string() || type->str() != "request") continue;
    ScriptedDapRequest request;
    if (const core::Json* seq = message.find("seq"); seq && seq->is_number())
      request.seq = static_cast<int>(seq->number());
    if (const core::Json* command = message.find("command");
        command && command->is_string())
      request.command = command->str();
    if (const core::Json* args = message.find("arguments")) request.arguments = *args;
    out.push_back(std::move(request));
  }
  return out;
}

const ScriptedDapRequest* last_dap_request(const std::vector<ScriptedDapRequest>& requests,
                                          const std::string& command) {
  for (auto it = requests.rbegin(); it != requests.rend(); ++it)
    if (it->command == command) return &*it;
  return nullptr;
}

std::vector<std::string> dap_filters(const ScriptedDapRequest& request) {
  std::vector<std::string> out;
  const core::Json* filters = request.arguments.find("filters");
  if (!filters || !filters->array_items()) return out;
  for (const core::Json& item : *filters->array_items())
    if (item.is_string()) out.push_back(item.str());
  return out;
}

std::string dap_frame(const std::string& message) {
  return "Content-Length: " + std::to_string(message.size()) + "\r\n\r\n" + message;
}

std::string dap_response(int request_seq, const std::string& command,
                         const std::string& body = "{}") {
  return "{\"seq\":1,\"type\":\"response\",\"request_seq\":" + std::to_string(request_seq) +
         ",\"command\":\"" + command + "\",\"success\":true,\"body\":" + body + "}";
}

std::string dap_event(const std::string& event, const std::string& body = "{}") {
  return "{\"seq\":1,\"type\":\"event\",\"event\":\"" + event + "\",\"body\":" + body + "}";
}

class RecordingProcessHost : public ui::ProcessHost {
 public:
  void start(const std::string& command) override {
    commands.push_back(command);
    alive = true;
    exit_code = -1;
  }
  bool running() const override { return alive; }
  std::string take_output() override { return {}; }
  int poll() override {
    if (exit_code >= 0) alive = false;
    return exit_code;
  }
  void kill() override { alive = false; }
  int fd() const override { return -1; }
  void write(std::string_view data) override { input += data; }

  bool alive = false;
  int exit_code = -1;
  std::vector<std::string> commands;
  std::string input;
};

class OutputProcessHost : public RecordingProcessHost {
 public:
  std::string take_output() override { return std::move(output); }
  std::string output;
};

class FailingTransport : public core::LspTransport {
 public:
  bool start(const std::string&, const std::string&) override {
    ++starts;
    return false;
  }
  void write(std::string_view) override {}
  std::string read_available() override { return {}; }
  int fd() const override { return -1; }
  bool alive() const override { return false; }
  void stop() override {}
  int starts = 0;
};

std::string wide_toast_text(ui::Workspace& workspace) {
  WideToastPainter painter;
  workspace.draw(painter);
  std::string out;
  for (const std::string& line : painter.texts) {
    out += line;
    out += "\n";
  }
  return out;
}

std::string edit_json(int sl, int sc, int el, int ec, const std::string& text) {
  return "{\"range\":{\"start\":{\"line\":" + std::to_string(sl) + ",\"character\":" +
         std::to_string(sc) + "},\"end\":{\"line\":" + std::to_string(el) + ",\"character\":" +
         std::to_string(ec) + "}},\"newText\":\"" + text + "\"}";
}

void feed_apply_edit(core::LspClient& client, ScriptedTransport& transport, int id,
                     const std::string& edit) {
  const std::string body = "{\"jsonrpc\":\"2.0\",\"id\":" + std::to_string(id) +
                           ",\"method\":\"workspace/applyEdit\",\"params\":{\"edit\":" + edit +
                           "}}";
  transport.incoming += "Content-Length: " + std::to_string(body.size()) + "\r\n\r\n" + body;
  client.pump();
}

void test_named_recovery(const fs::path& root) {
  const fs::path source = root / "main.cpp";
  write_file(source, "int main() {}\n");
  std::string state_path;
  std::string rec_dir;
  {
    ui::Workspace workspace(ui::Theme{});
    workspace.open_path(source.string());
    workspace.text("// recovered\n");
    workspace.save_settings();
    state_path = workspace.state_file_path();
    rec_dir = workspace.recovery_dir_path();
    const std::string settings_text = read_file(core::io_path(state_path));
    check(settings_text.find("recovered") == std::string::npos,
          "未保存文本不再内嵌进状态文件");
    check(fs::exists(core::io_path(rec_dir)), "恢复快照写到独立用户目录");
    check(!fs::exists(root / ".quanta"), "普通打开与恢复快照不在项目目录建 .quanta/");
  }
  {
    ui::Workspace workspace(ui::Theme{});
    workspace.open_folder(root.string());
    workspace.restore_session();
    save(workspace);
  }
  check(read_file(source).find("// recovered") != std::string::npos,
        "新实例恢复并保存未保存修改");
  {
    ui::Workspace workspace(ui::Theme{});
    workspace.open_folder(root.string());
    workspace.save_settings();
  }
  check(read_file(core::io_path(state_path)).find("\"recovery\":[]") != std::string::npos,
        "文档保存后清空过期恢复快照");
  size_t leftover = 0;
  std::error_code leftover_ec;
  for (const auto& entry : fs::directory_iterator(core::io_path(rec_dir), leftover_ec))
    if (entry.is_regular_file()) ++leftover;
  check(!leftover_ec && leftover == 0, "过期恢复快照文件也被清理");
}

void test_breakpoint_persistence(const fs::path& root) {
  const fs::path dir = root / "bp-persist";
  const fs::path source = dir / "main.cpp";
  write_file(source, "int main() {\n  int a = 1;\n  int b = 2;\n  return a + b;\n}\n");
  const std::string abs = core::from_path(source);
  {
    ui::Workspace ws(ui::Theme{});
    ws.open_folder(dir.string());
    ws.open_path(source.string());
    ws.toggle_breakpoint_at(2);
    ws.toggle_breakpoint_at(4);
    check(ws.dap_points(abs).size() == 2, "断点切换后当前会话能看到断点");
  }
  {
    ui::Workspace ws(ui::Theme{});
    ws.open_folder(dir.string());
    const auto points = ws.dap_points(abs);
    bool line2 = false, line4 = false;
    for (const core::DapBreakpoint& p : points) {
      if (p.line == 2) line2 = true;
      if (p.line == 4) line4 = true;
    }
    check(points.size() == 2 && line2 && line4,
          "重新打开同一文件夹后自动恢复上次打过的断点");
    ws.delete_breakpoint(abs, 2);
  }
  {
    ui::Workspace ws(ui::Theme{});
    ws.open_folder(dir.string());
    const auto points = ws.dap_points(abs);
    check(points.size() == 1 && points.front().line == 4,
          "删除断点后持久化状态同步更新");
  }
  {
    const fs::path other = root / "bp-other";
    write_file(other / "main.cpp", "int main() { return 0; }\n");
    ui::Workspace ws(ui::Theme{});
    ws.open_folder(other.string());
    check(ws.dap_points(abs).empty(), "切换到另一个文件夹不会带入旧文件夹的断点");
  }
}

void test_deleted_source_recovery(const fs::path& root) {
  const fs::path source = root / "deleted.py";
  write_file(source, "print('before')\n");
  {
    ui::Workspace workspace(ui::Theme{});
    workspace.open_path(source.string());
    workspace.text("# deleted-source-backup\n");
    workspace.save_settings();
  }
  std::error_code ec;
  fs::remove(source, ec);
  {
    ui::Workspace workspace(ui::Theme{});
    workspace.open_folder(root.string());
    workspace.restore_session();
    save(workspace);
  }
  check(read_file(source).find("deleted-source-backup") != std::string::npos,
        "原文件删除后仍从恢复快照还原内容");
}

void test_untitled_recovery(const fs::path& root) {
  {
    ui::Workspace workspace(ui::Theme{});
    workspace.open_folder(root.string());
    workspace.new_blank();
    workspace.text("untitled-backup");
    workspace.save_settings();
  }
  const fs::path saved = root / "untitled.txt";
  {
    ui::Workspace workspace(ui::Theme{});
    workspace.open_folder(root.string());
    workspace.restore_session();
    workspace.pick_save_file = [&saved](const std::string&) { return saved.string(); };
    save(workspace);
  }
  check(read_file(saved) == "untitled-backup", "未命名标签也能恢复并另存");
}

void goto_line(ui::Workspace& workspace, int line) {
  ui::KeyEvent open;
  open.ctrl = true;
  open.code = 'g';
  workspace.key(open);
  workspace.text(std::to_string(line));
  ui::KeyEvent enter;
  enter.key = ui::Key::Enter;
  workspace.key(enter);
}

void test_view_recovery(const fs::path& root) {
  const fs::path first = root / "first.cpp";
  const fs::path second = root / "second.cpp";
  write_file(first, "first\n");
  write_file(second, "x\ny\nz\n");
  {
    ui::Workspace workspace(ui::Theme{});
    workspace.open_path(first.string());
    workspace.open_or_focus(second.string());
    goto_line(workspace, 2);
    workspace.text("R");
    workspace.save_settings();
  }
  {
    ui::Workspace workspace(ui::Theme{});
    workspace.open_folder(root.string());
    workspace.restore_session();
    workspace.text("Q");
    save(workspace);
  }
  check(read_file(second).find("x\nRQy") != std::string::npos, "会话恢复活动标签和光标行列");
  const fs::path unicode = root / "unicode-cursor.cpp";
  write_file(unicode, "中x\n");
  {
    ui::Workspace workspace(ui::Theme{});
    workspace.open_path(unicode.string());
    ui::KeyEvent right;
    right.key = ui::Key::Right;
    workspace.key(right);
    workspace.save_settings();
  }
  {
    ui::Workspace workspace(ui::Theme{});
    workspace.open_folder(root.string());
    workspace.restore_session();
    workspace.text("!");
    save(workspace);
  }
  check(read_file(unicode) == "中!x\n", "会话恢复中文后的光标按相同 UTF-8 字节位置还原");
}

void test_goto_line_and_column(const fs::path& root) {
  const fs::path source = root / "goto-column.cpp";
  write_file(source, "中x\nab\n");
  ui::Workspace workspace(ui::Theme{});
  workspace.open_path(source.string());
  ui::KeyEvent goto_cmd;
  goto_cmd.ctrl = true;
  goto_cmd.code = 'g';
  ui::KeyEvent enter;
  enter.key = ui::Key::Enter;
  workspace.key(goto_cmd);
  workspace.text("1:2");
  workspace.key(enter);
  workspace.text("!");
  save(workspace);
  check(read_file(source) == "中!x\nab\n", "Ctrl+G 行:列按中文字符列定位");
  workspace.key(goto_cmd);
  workspace.text("99:99");
  workspace.key(enter);
  workspace.text("!");
  save(workspace);
  check(read_file(source) == "中!x\nab\n!", "转到超出行列时收敛到文件末尾");
  ui::KeyEvent quick;
  quick.ctrl = true;
  quick.code = 'p';
  workspace.key(quick);
  workspace.text(":1:1");
  workspace.key(enter);
  workspace.text(">");
  save(workspace);
  check(read_file(source) == ">中!x\nab\n!", "快速打开支持 :行:列 字符定位");
}

void test_selection_recovery(const fs::path& root) {
  const fs::path source = root / "select.cpp";
  write_file(source, "abc\n");
  {
    ui::Workspace workspace(ui::Theme{});
    workspace.open_path(source.string());
    ui::KeyEvent select;
    select.key = ui::Key::Right;
    select.shift = true;
    workspace.key(select);
    workspace.save_settings();
  }
  MemoryClipboard clipboard;
  {
    ui::Workspace workspace(ui::Theme{});
    workspace.set_clipboard(&clipboard);
    workspace.open_folder(root.string());
    workspace.restore_session();
    ui::KeyEvent copy;
    copy.ctrl = true;
    copy.code = 'c';
    workspace.key(copy);
  }
  check(clipboard.value == "a", "会话恢复选区后可复制原选中内容");
}

void test_split_recovery(const fs::path& root) {
  const fs::path first = root / "split-a.cpp";
  const fs::path second = root / "split-b.cpp";
  write_file(first, "a\n");
  write_file(second, "b\n");
  const auto split = [&] {
    ui::KeyEvent event;
    event.ctrl = true;
    event.code = '\\';
    return event;
  };
  {
    ui::Workspace workspace(ui::Theme{});
    workspace.open_path(first.string());
    workspace.open_or_focus(second.string());
    workspace.key(split());
    workspace.save_settings();
  }
  std::string state_path;
  {
    ui::Workspace workspace(ui::Theme{});
    workspace.open_folder(root.string());
    workspace.restore_session();
    workspace.save_settings();
    state_path = workspace.state_file_path();
    check(read_file(core::io_path(state_path)).find("\"split\":0") != std::string::npos,
          "会话恢复分屏组");
    workspace.key(split());
    workspace.save_settings();
  }
  check(read_file(core::io_path(state_path)).find("\"split\":-1") != std::string::npos,
        "恢复后的分屏可以正常关闭");
}

void test_scroll_recovery(const fs::path& root) {
  const fs::path source = root / "scroll.cpp";
  std::string text;
  for (int i = 0; i < 100; ++i) text += "line" + std::to_string(i) + "\n";
  write_file(source, text);
  {
    ui::Workspace workspace(ui::Theme{});
    workspace.open_path(source.string());
    workspace.scroll_at(600, 400, 12);
    workspace.save_settings();
  }
  std::string state_path;
  {
    ui::Workspace workspace(ui::Theme{});
    workspace.open_folder(root.string());
    workspace.restore_session();
    workspace.save_settings();
    state_path = workspace.state_file_path();
  }
  check(read_file(core::io_path(state_path)).find("\"scroll\":12") != std::string::npos,
        "会话恢复滚动位置");
  {
    ui::Workspace ws(ui::Theme{});
    ws.set_metrics(8, 16, 20, 15);
    ws.resize(1280, 860);
    ws.open_path(source.string());
    const size_t before = ws.caret_offset();
    // 缩略图/滚动条拖拽不应残留 dragging_：松手后普通悬停移动不能变成拖选。
    ws.mouse_down(1278, 110, false);
    ws.mouse_up(1278, 110);
    ws.mouse_move(400, 300);
    check(ws.caret_offset() == before, "拖动缩略图松手后移动鼠标不会残留整段拖选");
  }
}

void test_global_empty_replace(const fs::path& root) {
  const fs::path project = root / "global-replace";
  const fs::path closed = project / "closed.cpp";
  const fs::path opened = project / "opened.cpp";
  const std::string needle = "QUANTA_EMPTY_NEEDLE";
  write_file(closed, needle + " closed\n");
  write_file(opened, needle + " opened\n");

  ui::Workspace workspace(ui::resolve_theme("Quanta Light"));
  workspace.resize(1280, 860);
  workspace.open_folder(project.string());
  workspace.open_or_focus(opened.string());
  ui::KeyEvent end;
  end.key = ui::Key::End;
  workspace.key(end);
  workspace.text("-dirty");

  ui::KeyEvent replace;
  replace.ctrl = true;
  replace.shift = true;
  replace.code = 'h';
  workspace.key(replace);
  workspace.text(needle);
  ui::KeyEvent enter;
  enter.key = ui::Key::Enter;
  workspace.key(enter);
  workspace.key(enter);  // 空替换串应当进入搜索，而不是被输入框吞掉。

  bool ready = false;
  for (int i = 0; i < 2000 && !ready; ++i) {
    ready = workspace.poll_search();
    if (!ready) std::this_thread::sleep_for(std::chrono::milliseconds(1));
  }
  check(ready, "空替换提交后收到后台搜索确认");

  cairo_surface_t* surface = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, 1280, 860);
  cairo_t* cr = cairo_create(surface);
  {
    ui::CairoPainter painter(cr, 1280, 860, 15);
    workspace.draw(painter);
  }
  const bool rendered = cairo_surface_write_to_png(
                            surface, "build/agent/global-replace-confirm.png") == CAIRO_STATUS_SUCCESS;
  cairo_destroy(cr);
  cairo_surface_destroy(surface);
  check(rendered, "全局替换确认菜单真实 Cairo 渲染");
  if (!ready) return;

  workspace.key(enter);
  check(read_file(closed) == " closed\n", "空替换通过确认菜单修改未打开文件");
  check(read_file(opened) == needle + " opened\n",
        "已打开脏文件替换不会绕过正式保存直接落盘");
  save(workspace);
  check(read_file(opened) == " opened-dirty\n", "已打开脏文件通过正式保存路径落盘");

  ui::KeyEvent commands;
  commands.ctrl = true;
  commands.shift = true;
  commands.code = 'p';
  workspace.key(commands);
  workspace.text("撤销全局替换");
  workspace.key(enter);
  check(read_file(closed) == needle + " closed\n", "全局撤销恢复未打开文件");
  check(read_file(opened) == " opened-dirty\n", "全局撤销保留原本脏文件的未保存状态");
  save(workspace);
  check(read_file(opened) == needle + " opened-dirty\n", "全局撤销恢复已打开脏文件内容");

  const std::string before_view = read_file(opened);
  ui::Workspace selected(ui::resolve_theme("Quanta Light"));
  selected.resize(1280, 860);
  MemoryClipboard clipboard;
  selected.set_clipboard(&clipboard);
  selected.open_folder(project.string());
  selected.open_or_focus(opened.string());
  ui::KeyEvent all;
  all.ctrl = true;
  all.code = 'a';
  selected.key(all);
  selected.key(replace);
  selected.text(needle);
  selected.key(enter);
  selected.key(enter);
  bool view_ready = false;
  for (int i = 0; i < 2000 && !view_ready; ++i) {
    view_ready = selected.poll_search();
    if (!view_ready) std::this_thread::sleep_for(std::chrono::milliseconds(1));
  }
  check(view_ready, "带全选的全局替换收到确认");
  if (!view_ready) return;
  selected.key(enter);
  save(selected);
  ui::KeyEvent undo;
  undo.ctrl = true;
  undo.code = 'z';
  selected.key(undo);
  ui::KeyEvent copy;
  copy.ctrl = true;
  copy.code = 'c';
  selected.key(copy);
  check(clipboard.value == before_view && selected.dirty(),
        "全局替换的编辑器撤销恢复原文和全选");
  ui::KeyEvent redo;
  redo.ctrl = true;
  redo.code = 'y';
  selected.key(redo);
  save(selected);
  check(read_file(opened) == " opened-dirty\n" && !selected.dirty(),
        "全局替换撤销后重做保持结果和保存状态");
}

void test_search_excludes_settings(const fs::path& root) {
  const fs::path project = root / "search-exclude";
  write_file(project / ".vscode" / "settings.json",
             R"({"search.exclude":{"**/build":true,"*.log":true}})");
  write_file(project / "keep.cpp", "EXCLUDE_NEEDLE keep\n");
  write_file(project / "build" / "skip.cpp", "EXCLUDE_NEEDLE build\n");
  write_file(project / "notes.log", "EXCLUDE_NEEDLE log\n");

  ui::Workspace workspace(ui::Theme{});
  workspace.resize(1280, 860);
  workspace.open_folder(project.string());
  ui::KeyEvent replace;
  replace.ctrl = true;
  replace.shift = true;
  replace.code = 'h';
  workspace.key(replace);
  workspace.text("EXCLUDE_NEEDLE");
  ui::KeyEvent enter;
  enter.key = ui::Key::Enter;
  workspace.key(enter);   // 第一段：查找串
  workspace.text("DONE");  // 第二段：替换串
  workspace.key(enter);   // 开始搜索
  bool ready = false;
  for (int i = 0; i < 2000 && !ready; ++i) {
    ready = workspace.poll_search();
    if (!ready) std::this_thread::sleep_for(std::chrono::milliseconds(1));
  }
  check(ready, "带排除规则的全局替换收到确认");
  if (!ready) return;
  workspace.key(enter);  // 执行确认菜单第一项
  check(read_file(project / "keep.cpp") == "DONE keep\n", "排除规则之外的文件被替换");
  check(read_file(project / "build" / "skip.cpp") == "EXCLUDE_NEEDLE build\n" &&
            read_file(project / "notes.log") == "EXCLUDE_NEEDLE log\n",
        "search.exclude 里的目录与文件名后缀不参与替换");
}

void test_sidebar_search_replace(const fs::path& root) {
  const fs::path project = root / "sidebar-replace";
  const fs::path a = project / "a.cpp";
  const fs::path b = project / "b.cpp";
  write_file(a, "Needle one\nother\n");
  write_file(b, "second needle Needle\n");

  ui::Workspace ws(ui::Theme{});
  ws.set_metrics(8, 16, 20, 15);
  ws.resize(1280, 860);
  ws.open_folder(project.string());
  const auto wait_search = [&ws] {
    for (int i = 0; i < 2000; ++i) {
      if (ws.poll_search()) return true;
      std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    return false;
  };
  ui::KeyEvent search;
  search.ctrl = true;
  search.shift = true;
  search.code = 'f';
  ws.key(search);
  ws.text("needle");
  ui::KeyEvent enter;
  enter.key = ui::Key::Enter;
  ws.key(enter);
  check(wait_search(), "侧栏搜索收到结果");
  PositionPainter p0;
  ws.draw(p0);
  double repl_x = -1;
  double repl_y = -1;
  double btn_x = -1;
  double btn_y = -1;
  for (const auto& e : p0.entries) {
    if (e.text.find("替换为") != std::string::npos) {
      repl_x = e.x;
      repl_y = e.baseline;
    }
    if (e.text == "全部替换") {
      btn_x = e.x;
      btn_y = e.baseline;
    }
  }
  check(repl_x > 0 && btn_x > 0, "全局搜索侧栏显示替换输入框与「全部替换」按钮");
  if (repl_x < 0 || btn_x < 0) return;
  ws.mouse_down(repl_x + 2, repl_y - 7, false);
  ws.text("VALUE");
  ws.mouse_down(btn_x + 5, btn_y - 7, false);
  // 当前结果已就绪：直接复用并同步弹出确认菜单，不再重跑一次后台搜索。
  ws.key(enter);
  check(read_file(a) == "VALUE one\nother\n" && read_file(b) == "second VALUE VALUE\n",
        "侧栏「全部替换」复用当前结果立即确认并替换所有匹配");

  // 替换后侧栏自动刷新搜索；改磁盘内容再用替换框回车触发一次。
  write_file(b, "second needle\n");
  PositionPainter p1;
  ws.draw(p1);
  double q_x = -1;
  double q_y = -1;
  for (const auto& e : p1.entries) {
    if (e.text == "needle") {
      q_x = e.x;
      q_y = e.baseline;
    }
  }
  check(q_x > 0, "侧栏搜索框仍可定位");
  if (q_x < 0) return;
  ws.mouse_down(q_x + 2, q_y - 7, false);
  ws.key(enter);
  check(wait_search(), "侧栏重新搜索收到结果");
  PositionPainter p2;
  ws.draw(p2);
  repl_x = -1;
  repl_y = -1;
  for (const auto& e : p2.entries) {
    if (e.text == "VALUE") {
      repl_x = e.x;
      repl_y = e.baseline;
    }
  }
  check(repl_x > 0, "替换输入框保留已输入的替换文本");
  if (repl_x < 0) return;
  ws.mouse_down(repl_x, repl_y - 7, false);
  ui::KeyEvent select_all;
  select_all.ctrl = true;
  select_all.code = 'a';
  ws.key(select_all);
  ws.text("-OTHER");
  ws.key(enter);
  check(read_file(b) == "second -OTHER\n", "替换框回车逐个替换当前命中");
  check(wait_search(), "逐个替换后侧栏自动刷新结果");
}

void test_sidebar_replace_filter_and_step(const fs::path& root) {
  const fs::path project = root / "sidebar-filter-replace";
  const fs::path a = project / "a.py";
  const fs::path b = project / "b.py";
  const fs::path c = project / "c.py";
  const fs::path d = project / "d.txt";
  for (const fs::path& f : {a, b, c, d}) write_file(f, "v = 123456\n");

  ui::Workspace ws(ui::Theme{});
  ws.set_metrics(8, 16, 20, 15);
  ws.resize(1280, 860);
  ws.open_folder(project.string());
  const auto wait_search = [&ws] {
    for (int i = 0; i < 2000; ++i) {
      if (ws.poll_search()) return true;
      std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    return false;
  };
  const auto find_text = [&](const std::string& needle, bool exact, double& x, double& y) {
    PositionPainter p;
    ws.draw(p);
    for (const auto& e : p.entries) {
      if (exact ? e.text == needle : e.text.find(needle) != std::string::npos) {
        x = e.x;
        y = e.baseline;
        return true;
      }
    }
    return false;
  };
  ui::KeyEvent enter;
  enter.key = ui::Key::Enter;
  ui::KeyEvent search;
  search.ctrl = true;
  search.shift = true;
  search.code = 'f';
  ws.key(search);
  double x = 0;
  double y = 0;
  check(find_text("包含：*.cpp", false, x, y), "侧栏过滤输入框可见");
  ws.mouse_down(x + 2, y - 7, false);
  ws.text("*.py");
  check(find_text("输入关键字后回车", false, x, y), "侧栏搜索输入框可见");
  ws.mouse_down(x + 2, y - 7, false);
  ws.text("123456");
  ws.key(enter);
  check(wait_search(), "带 *.py 过滤的搜索收到结果");
  check(find_text("替换为", false, x, y), "侧栏替换输入框可见");
  ws.mouse_down(x + 2, y - 7, false);
  ws.text("999999");
  check(find_text("全部替换", true, x, y), "全部替换按钮可见");
  ws.mouse_down(x + 5, y - 7, false);
  ws.key(enter);
  check(read_file(a) == "v = 999999\n" && read_file(b) == "v = 999999\n" &&
            read_file(c) == "v = 999999\n" && read_file(d) == "v = 123456\n",
        "带包含过滤的全部替换不会改动被排除的 .txt 文件");

  // 场景二：多命中选择后逐个替换，自动跳到下一条。
  const fs::path project2 = root / "sidebar-step-replace";
  const fs::path s_a = project2 / "a.py";
  const fs::path s_b = project2 / "b.py";
  const fs::path s_c = project2 / "c.py";
  const fs::path s_d = project2 / "d.txt";
  for (const fs::path& f : {s_a, s_b, s_c, s_d}) write_file(f, "v = 123456\n");

  ui::Workspace ws2(ui::Theme{});
  ws2.set_metrics(8, 16, 20, 15);
  ws2.resize(1280, 860);
  ws2.open_folder(project2.string());
  const auto wait_search2 = [&ws2] {
    for (int i = 0; i < 2000; ++i) {
      if (ws2.poll_search()) return true;
      std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    return false;
  };
  const auto find_text2 = [&](const std::string& needle, bool exact, double& x2, double& y2) {
    PositionPainter p;
    ws2.draw(p);
    for (const auto& e : p.entries) {
      if (exact ? e.text == needle : e.text.find(needle) != std::string::npos) {
        x2 = e.x;
        y2 = e.baseline;
        return true;
      }
    }
    return false;
  };
  ws2.key(search);
  check(find_text2("包含：*.cpp", false, x, y), "侧栏过滤输入框可见（逐个替换）");
  ws2.mouse_down(x + 2, y - 7, false);
  ws2.text("*.py");
  check(find_text2("输入关键字后回车", false, x, y), "侧栏搜索输入框可见（逐个替换）");
  ws2.mouse_down(x + 2, y - 7, false);
  ws2.text("123456");
  ws2.key(enter);
  check(wait_search2(), "逐个替换测试搜索结果就绪");
  check(find_text2("替换为", false, x, y), "替换输入框可见（逐个替换）");
  ws2.mouse_down(x + 2, y - 7, false);
  ws2.text("888888");
  ui::KeyEvent down;
  down.key = ui::Key::Down;
  ws2.key(down);
  ws2.key(down);
  check(find_text2("替换", true, x, y), "逐个替换按钮可见");
  ws2.mouse_down(x + 5, y - 7, false);
  check(read_file(s_b) == "v = 888888\n" && read_file(s_a) == "v = 123456\n" &&
            read_file(s_c) == "v = 123456\n" && read_file(s_d) == "v = 123456\n",
        "逐个替换只改当前选中的命中");
  check(wait_search2(), "逐个替换后自动刷新结果");
  check(find_text2("替换", true, x, y), "逐个替换按钮仍可见");
  ws2.mouse_down(x + 5, y - 7, false);
  check(read_file(s_c) == "v = 888888\n" && read_file(s_a) == "v = 123456\n" &&
            read_file(s_d) == "v = 123456\n",
        "逐个替换后自动选中下一条继续替换");
  check(wait_search2(), "下一条替换后结果刷新");
}

void test_sidebar_replace_pending_query(const fs::path& root) {
  // 查询改了但未回车就点全部替换：必须按新查询重新搜索后替换，不能用旧结果误改。
  const fs::path project = root / "sidebar-replace-pending";
  const fs::path alpha = project / "alpha.py";
  const fs::path beta = project / "beta.py";
  write_file(alpha, "foo bar\n");
  write_file(beta, "foo baz\n");
  ui::Workspace ws(ui::Theme{});
  ws.set_metrics(8, 16, 20, 15);
  ws.resize(1280, 860);
  ws.open_folder(project.string());
  const auto wait_search = [&ws] {
    for (int i = 0; i < 2000; ++i) {
      if (ws.poll_search()) return true;
      std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    return false;
  };
  const auto find_text = [&](const std::string& needle, bool exact, double& x, double& y) {
    PositionPainter p;
    ws.draw(p);
    for (const auto& e : p.entries) {
      if (exact ? e.text == needle : e.text.find(needle) != std::string::npos) {
        x = e.x;
        y = e.baseline;
        return true;
      }
    }
    return false;
  };
  ui::KeyEvent enter;
  enter.key = ui::Key::Enter;
  ui::KeyEvent search;
  search.ctrl = true;
  search.shift = true;
  search.code = 'f';
  ws.key(search);
  ws.text("foo");
  ws.key(enter);
  check(wait_search(), "待确认场景搜索收到结果");
  double x = 0;
  double y = 0;
  check(find_text("foo", true, x, y), "定位侧栏查询框");
  ws.mouse_down(x + 2, y - 7, false);
  ui::KeyEvent select_all;
  select_all.ctrl = true;
  select_all.code = 'a';
  ws.key(select_all);
  ws.text("bar");  // 只改查询，不回车
  check(find_text("替换为", false, x, y), "定位替换框（查询未回车）");
  ws.mouse_down(x + 2, y - 7, false);
  ws.text("zzz");
  check(find_text("全部替换", true, x, y), "定位全部替换按钮（查询未回车）");
  ws.mouse_down(x + 5, y - 7, false);
  check(wait_search(), "查询未回车时点全部替换会等待新查询搜索结果");
  ws.key(enter);
  check(read_file(alpha) == "foo zzz\n" && read_file(beta) == "foo baz\n",
        "查询未回车时全部替换按新查询而不是旧结果执行");
}

void test_sidebar_replace_while_searching(const fs::path& root) {
  // 搜索还在进行时点全部替换：挂起确认，结果回来后自动弹确认并替换。
  const fs::path project = root / "sidebar-replace-searching";
  const fs::path gamma = project / "gamma.py";
  write_file(gamma, "needle needle\n");
  ui::Workspace ws(ui::Theme{});
  ws.set_metrics(8, 16, 20, 15);
  ws.resize(1280, 860);
  ws.open_folder(project.string());
  const auto wait_search = [&ws] {
    for (int i = 0; i < 2000; ++i) {
      if (ws.poll_search()) return true;
      std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    return false;
  };
  const auto find_text = [&](const std::string& needle, bool exact, double& x, double& y) {
    PositionPainter p;
    ws.draw(p);
    for (const auto& e : p.entries) {
      if (exact ? e.text == needle : e.text.find(needle) != std::string::npos) {
        x = e.x;
        y = e.baseline;
        return true;
      }
    }
    return false;
  };
  ui::KeyEvent enter;
  enter.key = ui::Key::Enter;
  ui::KeyEvent search;
  search.ctrl = true;
  search.shift = true;
  search.code = 'f';
  ws.key(search);
  ws.text("needle");
  ws.key(enter);  // 启动搜索后不等结果，立刻操作替换
  double x = 0;
  double y = 0;
  check(find_text("替换为", false, x, y), "定位替换框（搜索中）");
  ws.mouse_down(x + 2, y - 7, false);
  ws.text("zzz");
  check(find_text("全部替换", true, x, y), "定位全部替换按钮（搜索中）");
  ws.mouse_down(x + 5, y - 7, false);
  check(wait_search(), "搜索进行中点全部替换在结果回来后弹出确认");
  ws.key(enter);
  check(read_file(gamma) == "zzz zzz\n", "搜索进行中的全部替换挂起后正确完成");
}

void test_global_replace_preserve_case(const fs::path& root) {
  const fs::path project = root / "replace-case";
  const fs::path target = project / "casing.cpp";
  write_file(target, "Target target TARGET\n");

  ui::Workspace workspace(ui::Theme{});
  workspace.resize(1280, 860);
  workspace.open_folder(project.string());
  ui::KeyEvent commands;
  commands.ctrl = true;
  commands.shift = true;
  commands.code = 'p';
  workspace.key(commands);
  workspace.text("保留大小写");
  ui::KeyEvent enter;
  enter.key = ui::Key::Enter;
  workspace.key(enter);

  // 全局替换沿用侧栏搜索的选项；默认就不区分大小写，不需要再按 Alt+C。
  ui::KeyEvent search;
  search.ctrl = true;
  search.shift = true;
  search.code = 'f';
  workspace.key(search);

  ui::KeyEvent replace;
  replace.ctrl = true;
  replace.shift = true;
  replace.code = 'h';
  workspace.key(replace);
  workspace.text("target");
  workspace.key(enter);
  workspace.text("value");
  workspace.key(enter);
  bool ready = false;
  for (int i = 0; i < 2000 && !ready; ++i) {
    ready = workspace.poll_search();
    if (!ready) std::this_thread::sleep_for(std::chrono::milliseconds(1));
  }
  check(ready, "保留大小写的全局替换收到确认");
  if (!ready) return;
  workspace.key(enter);
  check(read_file(target) == "Value value VALUE\n", "全局替换按每个命中的大小写形态改写");

  // 本地查找替换：AB 开关在替换行，Alt+P / 点击都能切换。
  write_file(target, "Target target TARGET\n");
  ui::Workspace local(ui::Theme{});
  local.resize(1280, 860);
  local.open_or_focus(target.string());
  ui::KeyEvent open_replace;
  open_replace.ctrl = true;
  open_replace.code = 'h';
  local.key(open_replace);
  local.text("target");
  ui::KeyEvent tab;
  tab.key = ui::Key::Tab;
  local.key(tab);
  local.text("value");
  ui::KeyEvent alt_p;
  alt_p.alt = true;
  alt_p.code = 'p';
  local.key(alt_p);
  ui::KeyEvent replace_all;
  replace_all.ctrl = true;
  replace_all.alt = true;
  replace_all.key = ui::Key::Enter;
  local.key(replace_all);
  save(local);
  check(read_file(target) == "Value value VALUE\n", "本地替换全部也遵守保留大小写开关");
}

void test_find_bar_click_editor_and_replace_toggle(const fs::path& root) {
  const fs::path f = root / "findbar-click.txt";
  write_file(f, "alpha beta gamma\n");
  ui::Workspace ws(ui::Theme{});
  ws.set_metrics(8, 16, 20, 15);
  ws.resize(1280, 860);
  ws.open_or_focus(f.string());
  ui::KeyEvent find;
  find.ctrl = true;
  find.code = 'f';
  ws.key(find);
  ws.text("beta");
  // 查找框开着时点编辑区：查找框自动收起，后续输入落到正文而不是继续进搜索框。
  ws.mouse_down(700, 400, false);
  ws.text("X");
  save(ws);
  check(read_file(f).find('X') != std::string::npos,
        "查找框打开时点编辑区即可直接输入，不用先手动关掉搜索框");

  const fs::path f2 = root / "findbar-toggle.txt";
  write_file(f2, "foo foo\n");
  ui::Workspace ws2(ui::Theme{});
  ws2.set_metrics(8, 16, 20, 15);
  ws2.resize(1280, 860);
  ws2.open_or_focus(f2.string());
  ws2.key(find);
  ws2.text("foo");
  PositionPainter p1;
  ws2.draw(p1);
  PositionPainter::Entry toggle{};
  for (const auto& e : p1.entries)
    if (e.text == "替换") toggle = e;
  check(!toggle.text.empty(), "Ctrl+F 查找框提供「替换」展开按钮");
  if (!toggle.text.empty()) ws2.mouse_down(toggle.x + 2, toggle.baseline - 6, false);
  PositionPainter p2;
  ws2.draw(p2);
  bool saw_repl_all = false;
  bool saw_repl_hint = false;
  for (const auto& e : p2.entries) {
    if (e.text == "全部替换") saw_repl_all = true;
    if (e.text == "替换为") saw_repl_hint = true;
  }
  check(saw_repl_all && saw_repl_hint, "点「替换」按钮展开替换行（替换输入框与全部替换）");
  ui::KeyEvent tab;
  tab.key = ui::Key::Tab;
  ws2.key(tab);
  ws2.text("bar");
  ui::KeyEvent repl_all;
  repl_all.ctrl = true;
  repl_all.alt = true;
  repl_all.key = ui::Key::Enter;
  ws2.key(repl_all);
  save(ws2);
  check(read_file(f2) == "bar bar\n", "查找框展开的替换行可直接完成全部替换");
}

void test_global_replace_cancellation(const fs::path& root) {
  const fs::path project = root / "replace-cancel";
  const fs::path latest = project / "latest.cpp";
  const fs::path cancelled = project / "cancelled.cpp";
  const fs::path repeated = project / "repeated.cpp";
  write_file(latest, "OLD_NEEDLE\nCURRENT_NEEDLE\n");
  write_file(cancelled, "CANCEL_NEEDLE\n");
  write_file(repeated, "DOUBLE_NEEDLE\n");

  ui::Workspace workspace(ui::Theme{});
  workspace.open_folder(project.string());
  ui::KeyEvent enter;
  enter.key = ui::Key::Enter;
  ui::KeyEvent escape;
  escape.key = ui::Key::Escape;
  const auto submit_replace = [&workspace, &enter](const std::string& query,
                                                   const std::string& replacement) {
    ui::KeyEvent show;
    show.ctrl = true;
    show.shift = true;
    show.code = 'h';
    workspace.key(show);
    workspace.text(query);
    workspace.key(enter);
    workspace.text(replacement);
    workspace.key(enter);
  };
  const auto wait_confirmation = [&workspace] {
    for (int i = 0; i < 2000; ++i) {
      if (workspace.poll_search()) return true;
      std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    return false;
  };

  submit_replace("OLD_NEEDLE", "-stale");
  workspace.key(escape);
  submit_replace("CURRENT_NEEDLE", "-latest");
  check(wait_confirmation(), "取消旧替换后仍收到最新搜索确认");
  workspace.key(enter);
  check(read_file(latest) == "OLD_NEEDLE\n-latest\n",
        "取消和过期搜索结果不会修改文件");

  submit_replace("CANCEL_NEEDLE", "-cancelled");
  check(wait_confirmation(), "替换确认菜单可以再次打开");
  workspace.key(escape);
  check(read_file(cancelled) == "CANCEL_NEEDLE\n", "取消确认菜单不会替换文件");

  submit_replace("DOUBLE_NEEDLE", "DOUBLE_NEEDLE_DOUBLE_NEEDLE");
  check(wait_confirmation(), "重复确认测试收到搜索确认");
  workspace.key(enter);
  check(read_file(repeated) == "DOUBLE_NEEDLE_DOUBLE_NEEDLE\n", "确认菜单执行一次替换");
  workspace.key(enter);
  check(read_file(repeated) == "DOUBLE_NEEDLE_DOUBLE_NEEDLE\n",
        "确认后重复回车不会再次执行全局替换");
}

void test_global_replace_partial_failure(const fs::path& root) {
  const fs::path project = root / "replace-partial-failure";
  // 只读文件挡不住 POSIX 的 rename（只影响写入内容，不影响替换），得让所在目录不可写；
  // good 放另一个目录，才不会连带失败。
  const fs::path good = project / "good" / "good.cpp";
  const fs::path missing = project / "missing.cpp";
  const fs::path locked = project / "locked" / "locked.cpp";
  write_file(good, "PARTIAL_NEEDLE good\n");
  write_file(missing, "PARTIAL_NEEDLE missing\n");
  write_file(locked, "PARTIAL_NEEDLE locked\n");

  ui::Workspace workspace(ui::Theme{});
  workspace.open_folder(project.string());
  ui::KeyEvent show;
  show.ctrl = true;
  show.shift = true;
  show.code = 'h';
  workspace.key(show);
  workspace.text("PARTIAL_NEEDLE");
  ui::KeyEvent enter;
  enter.key = ui::Key::Enter;
  workspace.key(enter);
  workspace.text("-saved");
  workspace.key(enter);
  bool ready = false;
  for (int i = 0; i < 2000 && !ready; ++i) {
    ready = workspace.poll_search();
    if (!ready) std::this_thread::sleep_for(std::chrono::milliseconds(1));
  }
  check(ready, "部分失败测试收到替换确认");
  if (!ready) return;

  std::error_code ec;
  fs::remove(missing, ec);
  check(ec == std::error_code{}, "部分失败测试成功移除待替换文件");
#ifdef _WIN32
  fs::permissions(locked, fs::perms::owner_write, fs::perm_options::remove, ec);
#else
  fs::permissions(locked.parent_path(), fs::perms::owner_write, fs::perm_options::remove, ec);
#endif
  check(ec == std::error_code{}, "部分失败测试成功设置只读文件");
  workspace.key(enter);
  check(read_file(good) == "-saved good\n", "单文件读取或保存失败不阻断其他文件替换");
  check(!fs::exists(missing), "读取失败的文件不会被静默重建");
  check(read_file(locked) == "PARTIAL_NEEDLE locked\n", "保存失败保留只读文件原内容");

  ui::KeyEvent commands;
  commands.ctrl = true;
  commands.shift = true;
  commands.code = 'p';
  workspace.key(commands);
  workspace.text("撤销全局替换");
  workspace.key(enter);
  check(read_file(good) == "PARTIAL_NEEDLE good\n", "部分失败后仍能撤销成功文件");
  check(!fs::exists(missing), "撤销部分替换不会恢复未执行的文件");
  check(read_file(locked) == "PARTIAL_NEEDLE locked\n", "撤销不会改动保存失败的文件");
#ifdef _WIN32
  fs::permissions(locked, fs::perms::owner_write, fs::perm_options::add, ec);
#else
  fs::permissions(locked.parent_path(), fs::perms::owner_write, fs::perm_options::add, ec);
#endif
}

void test_local_regex_replace(const fs::path& root) {
  const auto replace_all = [](ui::Workspace& workspace, const std::string& query,
                              const std::string& replacement, bool in_selection = false) {
    ui::KeyEvent open;
    open.ctrl = true;
    open.code = 'h';
    workspace.key(open);
    ui::KeyEvent regex;
    regex.alt = true;
    regex.code = 'r';
    workspace.key(regex);
    if (in_selection) {
      ui::KeyEvent selection;
      selection.alt = true;
      selection.code = 'l';
      workspace.key(selection);
    }
    workspace.text(query);
    ui::KeyEvent tab;
    tab.key = ui::Key::Tab;
    workspace.key(tab);
    workspace.text(replacement);
    ui::KeyEvent all;
    all.ctrl = true;
    all.alt = true;
    all.key = ui::Key::Enter;
    workspace.key(all);
    ui::KeyEvent escape;
    escape.key = ui::Key::Escape;
    workspace.key(escape);
  };
  const auto undo = [](ui::Workspace& workspace) {
    ui::KeyEvent event;
    event.ctrl = true;
    event.code = 'z';
    workspace.key(event);
  };

  const fs::path captures = root / "local-captures.txt";
  write_file(captures, "abc-123\n");
  {
    ui::Workspace workspace(ui::Theme{});
    workspace.open_path(captures.string());
    replace_all(workspace, "([a-z]+)-([0-9]+)", "${2}:$1:$0:$$:\\n");
    save(workspace);
    check(read_file(captures) == "123:abc:abc-123:$:\n\n",
          "单文件正则替换统一捕获组美元符和换行展开");
    undo(workspace);
    save(workspace);
    check(read_file(captures) == "abc-123\n", "单文件全部替换只需一次撤销");
  }

  const fs::path empty = root / "local-empty-match.txt";
  write_file(empty, "ab\n");
  {
    ui::Workspace workspace(ui::Theme{});
    workspace.open_path(empty.string());
    replace_all(workspace, "(?=a|b)", "X");
    save(workspace);
    check(read_file(empty) == "XaXb\n", "单文件替换支持多个零长度正则命中");
    undo(workspace);
    save(workspace);
    check(read_file(empty) == "ab\n", "零长度全部替换也能一次撤销");
  }

  const fs::path selection = root / "local-selection-regex.txt";
  write_file(selection, "skip-111\nkeep-222\nskip-333\n");
  {
    ui::Workspace workspace(ui::Theme{});
    workspace.open_path(selection.string());
    ui::KeyEvent down;
    down.key = ui::Key::Down;
    workspace.key(down);
    ui::KeyEvent end;
    end.key = ui::Key::End;
    end.shift = true;
    workspace.key(end);
    replace_all(workspace, "([a-z]+)-([0-9]+)", "$2:$1", true);
    save(workspace);
    check(read_file(selection) == "skip-111\n222:keep\nskip-333\n",
          "选区内替换保留过滤后命中的正确捕获组");
  }

  const fs::path dangerous = root / "local-dangerous-regex.txt";
  const std::string dangerous_text = "aaaaaaaaaaaaaaaaaaaaaaaab\n";
  write_file(dangerous, dangerous_text);
  {
    ui::Workspace workspace(ui::Theme{});
    workspace.open_path(dangerous.string());
    replace_all(workspace, "(a+)+$", "X");
    save(workspace);
    check(read_file(dangerous) == dangerous_text, "单文件高风险正则不会执行或修改文档");
  }

  const fs::path excessive = root / "local-excessive-matches.txt";
  const std::string excessive_text(ui::EditorView::kMaxMatchResults, 'a');
  write_file(excessive, excessive_text);
  {
    ui::Workspace workspace(ui::Theme{});
    workspace.open_path(excessive.string());
    replace_all(workspace, "x*", "X");
    save(workspace);
    check(read_file(excessive) == excessive_text,
          "命中超过上限时全部替换不会只修改前一批结果");
  }
}

void test_cpp_compile_uses_workspace_temp(const fs::path& root) {
  const fs::path source = root / "compile-temp.cpp";
  write_file(source,
             "#include <span>\n"
             "consteval int answer() { return 42; }\n"
             "int main() { int values[] = {1, 2}; std::span<int> view(values); "
             "return answer() == 42 && view.size() == 2 ? 0 : 1; }\n");
  // 不可写目录按平台给：Windows 是不存在的盘符，POSIX 用 /proc 下不存在的路径
#ifdef _WIN32
  constexpr const char* kNoWrite = "Z:\\quanta-no-write";
#else
  constexpr const char* kNoWrite = "/proc/quanta-no-write";
#endif
  const auto saved_env = [](const char* name) {
    const char* value = std::getenv(name);
    return std::string(value ? value : "");
  };
  const std::string saved_tmpdir = saved_env("TMPDIR");
  const std::string saved_temp = saved_env("TEMP");
  const std::string saved_tmp = saved_env("TMP");
  set_env("TMPDIR", kNoWrite);
  set_env("TEMP", kNoWrite);
  set_env("TMP", kNoWrite);
  platform::ProcessHost process;
  ui::Workspace workspace(ui::Theme{});
  workspace.set_process_host(&process);
  workspace.open_path(source.string());
  workspace.run_current(true);
  int code = -1;
  std::string output;
  for (int i = 0; i < 1500; ++i) {
    output += process.take_output();
    code = process.poll();
    if (code >= 0) break;
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
  }
  output += process.take_output();
  if (code != 0) std::printf("%s\n", output.c_str());
  check(code == 0, "Workspace 编译不依赖系统临时目录");
  check(fs::exists(core::io_path(workspace.run_bin_dir_for(root.string())) /
                   core::shell::exe_name("compile-temp")),
        "Workspace 在用户缓存目录生成真实可执行文件");
  check(!fs::exists(root / ".quanta"), "单文件编译不在源码目录建 .quanta/");
  // 恢复原始 TEMP/TMP：后面的用例（含非 ASCII 影子目录）依赖真实的临时目录。
  set_env("TMPDIR", saved_tmpdir.c_str());
  set_env("TEMP", saved_temp.c_str());
  set_env("TMP", saved_tmp.c_str());
}

void test_compile_problems_ansi(const fs::path& root) {
  const fs::path source = root / "problem-ansi.cpp";
  write_file(source, "int main() { return 0; }\n");
  const std::string abs = core::from_path(fs::absolute(source).lexically_normal());
  {
    OutputProcessHost process;
    process.output =
        "\x1b[01m\x1b[K" + abs + ":2:11:\x1b[m\x1b[K "
        "\x1b[01;31m\x1b[Kerror: \x1b[m\x1b[Kexpected ';' before '}' token\n"
        "C:\\work\\main.cpp:7:5: error: windows drive path\n"
        "C:\\work\\main.cpp:9:2: warning: plain clang warning\n"
        "\x1b]8;;file:///hyperlink\x07" + abs +
        ":12:3: error: osc hyperlink\x1b]8;;\x07\n";
    ui::Workspace workspace(ui::Theme{});
    workspace.set_process_host(&process);
    workspace.open_path(source.string());
    workspace.run_current(true);
    process.exit_code = 1;
    workspace.poll_process();
    const std::vector<ui::Problems::Row> rows = workspace.problem_rows();
    bool colored_error = false;
    bool colored_osc = false;
    bool windows_error = false;
    bool plain_warning = false;
    for (const ui::Problems::Row& row : rows) {
      if (row.severity == 1 && row.row == 1 && row.col == 10 &&
          row.message.find("expected") != std::string::npos)
        colored_error = true;
      if (row.severity == 1 && row.row == 11 && row.col == 2 &&
          row.message.find("osc hyperlink") != std::string::npos)
        colored_osc = true;
      if (row.severity == 1 && row.row == 6 && row.col == 4 &&
          row.message.find("windows drive path") != std::string::npos &&
          row.path.find("main.cpp") != std::string::npos)
        windows_error = true;
      if (row.severity == 2 && row.row == 8 && row.col == 1 &&
          row.message.find("plain clang warning") != std::string::npos)
        plain_warning = true;
    }
    check(colored_error && colored_osc && windows_error && plain_warning,
          "彩色/OSC/非彩色诊断与 Windows 盘符路径都能进入问题列表");
  }
  if (!tool_available(std::string(core::shell::kCxx))) {
    std::printf("SKIP 未安装 g++，跳过真实彩色编译诊断回归\n");
    return;
  }
  const fs::path bad = root / "problem-gpp.cpp";
  const std::string bad_text = "int main() {\n  return 0\n}\n";
  write_file(bad, bad_text);
  platform::ProcessHost process;
  ui::Workspace workspace(ui::Theme{});
  workspace.set_process_host(&process);
  workspace.open_path(bad.string());
  workspace.run_current(true);
  for (int i = 0; i < 3000; ++i) {
    workspace.poll_process();
    if (!workspace.process_running()) break;
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
  }
  workspace.poll_process();
  const std::vector<ui::Problems::Row> rows = workspace.problem_rows();
  int error_index = -1;
  for (size_t i = 0; i < rows.size(); ++i) {
    const ui::Problems::Row& row = rows[i];
    if (row.severity == 1 && row.row == 1 && row.col == 10 &&
        row.path.find("problem-gpp.cpp") != std::string::npos) {
      error_index = static_cast<int>(i);
      break;
    }
  }
  check(error_index >= 0, "真实 g++ 彩色诊断进入问题列表且行列正确");
  if (error_index >= 0) {
    workspace.toggle_problems();
    workspace.open_problem(error_index);
    const size_t expected_caret = bad_text.find('\n') + 1 + 10;
    check(workspace.caret_offset() == expected_caret, "问题列表条目可跳转到错误行列");
  }
}

void test_workspace_f5_continue_inline(const fs::path& root) {
#ifdef __APPLE__
  if (!std::getenv("QUANTA_TEST_CXX_DAP")) return;
#else
  if (!gdb_available()) return;
#endif
  const fs::path source = root / "f5-continue-inline.cpp";
  write_file(source,
             "int main() {\n"
             "  int a = 1;\n"
             "  int b = 2;\n"
             "  a = a + b;\n"
             "  int c = a + b;\n"
             "  return a + c;\n"
             "}\n");
  platform::ProcessHost process;
  core::DapClient dap;
  dap.attach(std::make_unique<platform::Subprocess>());
  ui::Workspace workspace(ui::Theme{});
  workspace.set_process_host(&process);
  workspace.set_dap_client(&dap);
  workspace.set_metrics(8, 16, 20, 15);
  workspace.resize(1280, 860);
  int stack_line = 0;
  int vars_count = 0;
  bool vars_repaint = false;
  bool terminated = false;
  dap.on_ready = [&] { workspace.debug_on_ready(); };
  dap.on_stopped = [&](const std::string&, int, const std::string& reason) {
    workspace.debug_on_stopped(reason);
  };
  dap.on_stack = [&](const std::vector<core::DapFrame>& frames) {
    if (!frames.empty()) stack_line = frames.front().line;
    workspace.debug_on_stack(frames);
  };
  dap.on_variables = [&](const std::vector<core::DapVar>& vars) {
    ++vars_count;
    workspace.debug_on_variables(vars);
  };
  dap.on_continued = [&] { workspace.debug_on_continued(); };
  dap.on_terminated = [&] {
    terminated = true;
    workspace.debug_on_terminated();
  };
  dap.on_output = [&](const std::string& text) { workspace.debug_output(text); };
  dap.on_log = [&](const std::string& text) { workspace.debug_log(text); };
  workspace.open_path(source.string());
  workspace.toggle_breakpoint_at(3);
  workspace.toggle_breakpoint_at(5);
  ui::KeyEvent start;
  start.key = ui::Key::F5;
  workspace.key(start);
  const auto has_inline = [&](const std::string& needle) {
    PositionPainter p;
    workspace.draw(p);
    for (const auto& e : p.entries)
      if (e.x > 400.0 && e.baseline > 80.0 && e.baseline < 500.0 &&
          e.text.find(needle) != std::string::npos)
        return true;
    return false;
  };
  bool first_ok = false, second_ok = false, continued = false;
  bool first_inline = false, second_inline = false;
  int vars_before_continue = 0;
  int prev_vars = 0;
  for (int i = 0; i < 2000 && !terminated; ++i) {
    workspace.poll_process();
    dap.pump();
    const bool rep = workspace.lsp_tick();
    if (vars_count != prev_vars) {
      if (rep) vars_repaint = true;
      prev_vars = vars_count;
    }
    if (stack_line == 3 && vars_count > 0 && !first_ok) {
      first_ok = true;
      first_inline = has_inline("a = 1");
      vars_before_continue = vars_count;
      workspace.debug_start_or_continue();
      continued = true;
    } else if (continued && stack_line == 5 && vars_count > vars_before_continue && !second_ok) {
      second_ok = true;
      second_inline = has_inline("a = 3") && has_inline("b = 2");
      workspace.debug_start_or_continue();
      break;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
  }
  check(first_ok && first_inline, "真实 gdb：首次 F5 停住即显示行内变量值");
  check(second_ok && vars_repaint && second_inline,
        "真实 gdb：F5 继续到下一个断点后立即显示更新后的行内变量值");
  dap.stop();
}

void test_workspace_f5_gdb(const fs::path& root) {
#ifdef __APPLE__
  if (!std::getenv("QUANTA_TEST_CXX_DAP")) {
    std::printf("SKIP macOS SSH/CI 非交互会话无 debugserver 权限，设 QUANTA_TEST_CXX_DAP=1 可测 lldb-dap\n");
    return;
  }
#else
  if (!gdb_available()) { std::printf("SKIP 未安装 gdb，跳过 C++ 调试回归\n"); return; }
#endif
  const fs::path source = root / "workspace-f5.cpp";
  write_file(source, "int main() {\n  int value = 42;\n  value++;\n  return value - 43;\n}\n");
  platform::ProcessHost process;
  core::DapClient dap;
  dap.attach(std::make_unique<platform::Subprocess>());
  ui::Workspace workspace(ui::Theme{});
  workspace.set_process_host(&process);
  workspace.set_dap_client(&dap);
  bool stopped = false;
  bool terminated = false;
  int stack_line = 0;
  dap.on_ready = [&] { workspace.debug_on_ready(); };
  dap.on_stopped = [&](const std::string&, int, const std::string& reason) {
    stopped = true;
    workspace.debug_on_stopped(reason);
  };
  dap.on_stack = [&](const std::vector<core::DapFrame>& frames) {
    if (!frames.empty()) stack_line = frames.front().line;
    workspace.debug_on_stack(frames);
  };
  dap.on_variables = [&](const std::vector<core::DapVar>& vars) {
    workspace.debug_on_variables(vars);
  };
  dap.on_continued = [&] { workspace.debug_on_continued(); };
  dap.on_terminated = [&] {
    terminated = true;
    workspace.debug_on_terminated();
  };
  dap.on_output = [&](const std::string& text) { workspace.debug_output(text); };
  dap.on_log = [&](const std::string& text) { workspace.debug_log(text); };

  workspace.open_path(source.string());
  workspace.toggle_breakpoint_at(3);
  ui::KeyEvent start;
  start.key = ui::Key::F5;
  workspace.key(start);
  bool stepped = false;
  bool restarted = false;
  bool continued = false;
  for (int i = 0; i < 2000 && !terminated; ++i) {
    workspace.poll_process();
    dap.pump();
    if (stack_line == 3 && !stepped) {
      stepped = true;
      workspace.debug_step_over();
    } else if (stack_line == 4 && !restarted) {
      restarted = true;
      workspace.debug_restart();
      terminated = false;  // 上一次会话的终止事件不能终止新会话的轮询。
    } else if (restarted && stack_line == 3 && !continued) {
      continued = true;
      workspace.debug_start_or_continue();
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
  }
  check(stopped && stack_line == 3, "Workspace F5 预编译后命中原始源码断点");
  check(stepped && restarted, "Workspace 单步后重启回到原始启动文件");
  check(continued && terminated, "Workspace F5 继续后程序正常退出");
  check(!workspace.debugging(), "Workspace 调试退出后状态正确复位");
  dap.stop();
}

void run_path_debug_case(const fs::path& root, const std::string& dir_name,
                         const std::string& label) {
  if (!gdb_available()) {
    std::printf("SKIP 未安装 gdb，跳过%s调试回归\n", label.c_str());
    return;
  }
  const std::string project_dir = core::from_path(root) + "/" + dir_name;
  const std::string source = project_dir + "/main.cpp";
  const std::string code = "int main() {\n  int value = 42;\n  return value - 43;\n}\n";
  std::error_code ec;
  fs::create_directories(core::io_path(project_dir), ec);
  check(!ec && core::write_all(source, code), (label + "：源文件写入").c_str());
  if (ec) return;
#ifdef _WIN32
  const std::string alias = platform::ascii_alias_dir(project_dir);
  check(!alias.empty(), (label + "：平台能创建 ASCII 影子目录").c_str());
#endif

  platform::ProcessHost process;
  core::DapClient dap;
  dap.attach(std::make_unique<platform::Subprocess>());
  ui::Workspace workspace(ui::Theme{});
  workspace.set_process_host(&process);
  workspace.set_dap_client(&dap);
  workspace.ascii_alias_factory = [](const std::string& dir) {
    return platform::ascii_alias_dir(dir);
  };
  bool stopped = false;
  bool terminated = false;
  int stack_line = 0;
  bool have_value = false;
  bool have_eval = false;
  std::string eval_value;
  std::string dap_log;
  dap.on_ready = [&] { workspace.debug_on_ready(); };
  dap.on_stopped = [&](const std::string&, int, const std::string& reason) {
    stopped = true;
    workspace.debug_on_stopped(reason);
  };
  dap.on_stack = [&](const std::vector<core::DapFrame>& frames) {
    if (!frames.empty()) stack_line = frames.front().line;
    workspace.debug_on_stack(frames);
  };
  dap.on_variables = [&](const std::vector<core::DapVar>& vars) {
    for (const auto& var : vars)
      if (var.name == "value") have_value = true;
    workspace.debug_on_variables(vars);
  };
  dap.on_evaluate = [&](const std::string& value) {
    eval_value = value;
    have_eval = true;
  };
  dap.on_continued = [&] { workspace.debug_on_continued(); };
  dap.on_terminated = [&] {
    terminated = true;
    workspace.debug_on_terminated();
  };
  dap.on_output = [&](const std::string& text) { workspace.debug_output(text); };
  dap.on_log = [&](const std::string& text) {
    dap_log += text;
    workspace.debug_log(text);
  };

  workspace.open_path(source);
  workspace.toggle_breakpoint_at(3);
  ui::KeyEvent start;
  start.key = ui::Key::F5;
  workspace.key(start);
  for (int i = 0; i < 3000 && !terminated && stack_line == 0; ++i) {
    workspace.poll_process();
    dap.pump();
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
  }
  if (!stopped || stack_line != 3)
    std::printf("DEBUG %s: stopped=%d stack_line=%d log=%s\n", label.c_str(),
                stopped ? 1 : 0, stack_line, dap_log.c_str());
  check(stopped && stack_line == 3,
        (label + "：F5 命中源码断点（走 ASCII 影子路径）").c_str());
  check(fs::exists(core::io_path(workspace.run_bin_dir_for(project_dir)) /
                   core::shell::exe_name("main")),
        (label + "：编译出的程序落在用户缓存目录").c_str());
  check(!fs::exists(core::io_path(project_dir + "/.quanta")),
        (label + "：F5 编译调试不在源码目录建 .quanta/").c_str());
  if (stopped) {
    for (int i = 0; i < 500 && !have_value; ++i) {
      dap.pump();
      std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    check(have_value, (label + "：停止时能看到局部变量 value").c_str());
    dap.evaluate("value + 1");
    for (int i = 0; i < 500 && !have_eval; ++i) {
      dap.pump();
      std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    check(have_eval && eval_value.find("43") != std::string::npos,
          (label + "：求值 value + 1 得到 43").c_str());
    workspace.debug_start_or_continue();
    for (int i = 0; i < 1500 && !terminated; ++i) {
      workspace.poll_process();
      dap.pump();
      std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    check(terminated, (label + "：继续后程序正常退出").c_str());
  }
  dap.stop();
  // 清理必须走平台 remove_tree：长路径 std::filesystem 清理会卡死，还会拖垮 TempDir。
  platform::remove_tree(project_dir);
}

void test_workspace_long_path_lsp(const fs::path& root) {
  if (!tool_available("clangd")) {
    std::printf("SKIP 未安装 clangd，跳过超长路径 LSP 回归\n");
    return;
  }
  const std::string project_dir = core::from_path(root) + "/" + std::string(240, 'N');
  const std::string source = project_dir + "/main.cpp";
  std::error_code ec;
  fs::create_directories(core::io_path(project_dir), ec);
  check(!ec && core::write_all(source, "int main() { return 0; }\n"),
        "超长路径 LSP 用例源码写入");
  if (ec) return;

  core::LspClient client;
  client.attach(std::make_unique<platform::Subprocess>());
  ui::Workspace workspace(ui::Theme{});
  workspace.set_lsp_servers(&client, nullptr);
  workspace.ascii_alias_factory = [](const std::string& dir) {
    return platform::ascii_alias_dir(dir);
  };
  workspace.open_path(source);
  for (int i = 0; i < 800 && !client.running(); ++i) {
    client.pump();
    workspace.lsp_tick();
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
  }
  check(client.running(), "超长路径工作区能拉起 clangd（cwd 走 ASCII 影子）");
  client.stop();
  platform::remove_tree(project_dir);
}

void test_workspace_chinese_path_debug(const fs::path& root) {
  run_path_debug_case(root, "中文调试", "中文目录");
}

void test_workspace_long_path_debug(const fs::path& root) {
  run_path_debug_case(root, std::string(240, 'K'), "超长路径");
}

void test_debug_adapter_crash_recovery(const fs::path& root) {
  // 假适配器：走完 initialize/launch/configurationDone 后直接退出，模拟调试器崩溃。
  // 它不发 terminated 事件，界面不应该永远停在「运行中」。
  const fs::path project = root / "dap-crash";
  write_file(project / "main.py", "print('never runs')\n");
  write_file(project / "debugpy" / "__init__.py", "");
  write_file(project / "debugpy" / "adapter" / "__init__.py", "");
  write_file(project / "debugpy" / "adapter" / "__main__.py", R"PY(
import json
import sys


def read_message():
    headers = {}
    while True:
        line = sys.stdin.buffer.readline()
        if not line:
            return None
        line = line.strip()
        if not line:
            break
        key, _, value = line.decode("ascii").partition(":")
        headers[key.strip().lower()] = value.strip()
    length = int(headers.get("content-length", "0"))
    return json.loads(sys.stdin.buffer.read(length).decode("utf-8"))


def send(message):
    body = json.dumps(message).encode("utf-8")
    sys.stdout.buffer.write(b"Content-Length: %d\r\n\r\n" % len(body) + body)
    sys.stdout.buffer.flush()


with open("adapter-run.txt", "a", encoding="utf-8") as log:
    log.write("started\n")

while True:
    message = read_message()
    if message is None:
        break
    if message.get("type") != "request":
        continue
    command = message.get("command")
    if command == "initialize":
        send({"seq": 1, "type": "response", "request_seq": message["seq"], "success": True,
              "command": "initialize", "body": {"supportsConfigurationDoneRequest": True}})
        send({"seq": 2, "type": "event", "event": "initialized", "body": {}})
    elif command == "configurationDone":
        send({"seq": 3, "type": "response", "request_seq": message["seq"], "success": True,
              "command": "configurationDone", "body": {}})
        break
    else:
        send({"seq": 4, "type": "response", "request_seq": message["seq"], "success": True,
              "command": command, "body": {}})
)PY");

  platform::ProcessHost process;
  core::DapClient dap;
  dap.attach(std::make_unique<platform::Subprocess>());
  ui::Workspace workspace(ui::Theme{});
  workspace.set_process_host(&process);
  workspace.set_dap_client(&dap);
  int disconnects = 0;
  dap.on_ready = [&] { workspace.debug_on_ready(); };
  dap.on_disconnect = [&] {
    ++disconnects;
    workspace.debug_on_adapter_exit();
  };
  dap.on_terminated = [&] { workspace.debug_on_terminated(); };
  dap.on_log = [&](const std::string& text) { workspace.debug_log(text); };
  dap.on_output = [&](const std::string& text) { workspace.debug_output(text); };

  workspace.open_folder(project.string());
  workspace.open_path((project / "main.py").string());
  ui::KeyEvent start;
  start.key = ui::Key::F5;
  workspace.key(start);
  check(workspace.debugging(), "假适配器调试会话已启动");
  for (int i = 0; i < 600 && disconnects == 0; ++i) {
    dap.pump();
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
  }
  check(fs::exists(project / "adapter-run.txt"), "假适配器真的执行了 DAP 握手");
  check(disconnects == 1, "适配器崩溃被检测到且只上报一次");
  check(!workspace.debugging(), "适配器崩溃后调试状态复位");

  ToastPainter toast_view;
  workspace.draw(toast_view);
  bool toast_shown = false;
  for (const std::string& text : toast_view.texts)
    if (text.find("调试适配器") != std::string::npos) toast_shown = true;
  check(toast_shown, "适配器崩溃给出可见提示");

  // 复位后 F5 必须能重新拉起一个新适配器，而不是对着死进程发 continue。
  ui::KeyEvent again;
  again.key = ui::Key::F5;
  workspace.key(again);
  check(workspace.debugging(), "适配器崩溃后 F5 重新启动调试");
  for (int i = 0; i < 600 && disconnects < 2; ++i) {
    dap.pump();
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
  }
  check(disconnects == 2, "重启后的适配器崩溃同样被检测到");
  check(!workspace.debugging(), "重启崩溃后调试状态仍然可复位");
  size_t runs = 0;
  for (const char c : read_file(project / "adapter-run.txt"))
    if (c == '\n') ++runs;
  check(runs == 2, "重启确实启动了新的适配器进程而不是复用旧的");
  dap.stop();
}

void test_launch_json_comments(const fs::path& root) {
  const fs::path project = root / "launch-comments";
  const fs::path source = project / "main.cpp";
  const fs::path target = project / "custom-target.exe";
  write_file(source, "int main() {}\n");
  write_file(target, "test target\n");
  std::error_code time_ec;
  fs::last_write_time(target, fs::last_write_time(source) + std::chrono::seconds(2), time_ec);
  write_file(project / ".vscode" / "launch.json", R"({
  // VS Code 配置允许行注释
  "configurations": [{
    /* 块注释也不能让整份配置失效 */
    "program": "${workspaceFolder}/custom-target.exe",
    "cwd": "${workspaceFolder}/run-cwd",
    "args": ["--flag", "${fileBasename}", "${fileBasenameNoExtension}", "${fileExtname}", "${workspaceFolderBasename}", "${fileDirname}"],
  }],
})");
  auto transport = std::make_unique<ScriptedTransport>();
  ScriptedTransport* scripted = transport.get();
  core::DapClient dap;
  dap.attach(std::move(transport));
  ui::Workspace workspace(ui::Theme{});
  workspace.set_dap_client(&dap);
  workspace.open_path(source.string());
  ui::KeyEvent start;
  start.key = ui::Key::F5;
  workspace.key(start);
  const std::string response =
      R"({"seq":1,"type":"response","request_seq":1,"command":"initialize","success":true,"body":{}})";
  scripted->incoming += "Content-Length: " + std::to_string(response.size()) + "\r\n\r\n" + response;
  dap.pump();
  check(scripted->outgoing.find("custom-target.exe") != std::string::npos &&
            scripted->outgoing.find("run-cwd") != std::string::npos &&
            scripted->outgoing.find("--flag") != std::string::npos &&
            scripted->outgoing.find("main.cpp") != std::string::npos &&
            scripted->outgoing.find("launch-comments") != std::string::npos &&
            scripted->outgoing.find("\"main\"") != std::string::npos &&
            scripted->outgoing.find("\".cpp\"") != std::string::npos &&
            scripted->outgoing.find("${fileDirname}") == std::string::npos,
        "带注释 launch.json 的程序目录和常用路径变量进入 DAP 启动请求");
  dap.stop();
}

void test_launch_just_my_code_scripted(const fs::path& root) {
  struct Case {
    std::string name;
    std::string launch_json;
    bool expected;
    bool check_unverified_bp;
  };
  const std::vector<Case> cases = {
      {"default",
       R"({"configurations":[{"type":"debugpy","program":"${workspaceFolder}/main.py"}]})",
       true, true},
      {"top-false",
       R"({"justMyCode":false,"configurations":[{"type":"debugpy",)"
       R"("program":"${workspaceFolder}/main.py"}]})",
       false, false},
      {"config-false",
       R"({"configurations":[{"type":"debugpy","program":"${workspaceFolder}/main.py",)"
       R"("justMyCode":false}]})",
       false, false},
      {"config-overrides-top",
       R"({"justMyCode":false,"configurations":[{"type":"debugpy",)"
       R"("program":"${workspaceFolder}/main.py","justMyCode":true}]})",
       true, false},
  };
  for (const Case& item : cases) {
    const fs::path project = root / ("just-my-code-" + item.name);
    const fs::path source = project / "main.py";
    write_file(source, "value = 1\n");
    write_file(project / ".vscode" / "launch.json", item.launch_json);
    auto transport = std::make_unique<ScriptedTransport>();
    ScriptedTransport* scripted = transport.get();
    core::DapClient dap;
    dap.attach(std::move(transport));
    ui::Workspace workspace(ui::Theme{});
    workspace.set_dap_client(&dap);
    workspace.set_metrics(8, 16, 20, 15);
    workspace.resize(1280, 860);
    std::string dap_log;
    dap.on_log = [&](const std::string& text) {
      dap_log += text;
      workspace.debug_log(text);
    };
    workspace.open_folder(project.string());
    workspace.open_path(source.string());
    if (item.check_unverified_bp) workspace.toggle_breakpoint_at(1);
    ui::KeyEvent start;
    start.key = ui::Key::F5;
    workspace.key(start);
    scripted->incoming += dap_frame(dap_response(1, "initialize", "{}"));
    dap.pump();
    auto requests = dap_requests(scripted->outgoing);
    const ScriptedDapRequest* launch = last_dap_request(requests, "launch");
    const core::Json* just_my_code =
        launch ? launch->arguments.find("justMyCode") : nullptr;
    check(launch && just_my_code && just_my_code->is_bool() &&
              just_my_code->boolean() == item.expected,
          (item.name + "：launch 请求透传 justMyCode").c_str());
    if (item.check_unverified_bp) {
      workspace.debug_on_ready();
      requests = dap_requests(scripted->outgoing);
      const ScriptedDapRequest* bp_request = last_dap_request(requests, "setBreakpoints");
      check(bp_request != nullptr, "脚本化：debug_on_ready 发送 setBreakpoints");
      if (bp_request) {
        scripted->outgoing.clear();
        scripted->incoming += dap_frame(dap_response(
            bp_request->seq, "setBreakpoints",
            "{\"breakpoints\":[{\"verified\":false,\"line\":1,"
            "\"message\":\"No symbol table is loaded\"}]}"));
        dap.pump();
        check(dap_log.find("断点未验证") != std::string::npos &&
                  dap_log.find("No symbol table is loaded") != std::string::npos,
              "setBreakpoints verified=false 的 message 写入调试面板");
      }
    }
    dap.stop();
  }
}

void test_launch_explicit_program(const fs::path& root) {
  {
    const fs::path project = root / "launch-explicit-program";
    const fs::path source = project / "main.cpp";
    const fs::path target = project / "app";
    write_file(source, "int main() { return 0; }\n");
    const std::string target_bytes = "prebuilt-target-bytes\n";
    write_file(target, target_bytes);
    std::error_code time_ec;
    fs::last_write_time(target, fs::last_write_time(source) - std::chrono::seconds(5),
                        time_ec);
    write_file(project / ".vscode" / "launch.json", R"({
      "configurations": [{
        "type": "cppdbg",
        "program": "${workspaceFolder}/app"
      }]
    })");
    RecordingProcessHost process;
    auto transport = std::make_unique<ScriptedTransport>();
    ScriptedTransport* scripted = transport.get();
    core::DapClient dap;
    dap.attach(std::move(transport));
    ui::Workspace workspace(ui::Theme{});
    workspace.set_process_host(&process);
    workspace.set_dap_client(&dap);
    workspace.open_folder(project.string());
    workspace.open_path(source.string());
    ui::KeyEvent start;
    start.key = ui::Key::F5;
    workspace.key(start);
    const std::string response =
        R"({"seq":1,"type":"response","request_seq":1,"command":"initialize","success":true,"body":{}})";
    scripted->incoming +=
        "Content-Length: " + std::to_string(response.size()) + "\r\n\r\n" + response;
    dap.pump();
    check(process.commands.empty(), "显式 program 比源文件旧时 F5 不启动单文件 g++ 编译");
    check(read_file(target) == target_bytes, "显式 program 目标文件内容不被覆盖");
    const auto requests = dap_requests(scripted->outgoing);
    const ScriptedDapRequest* launch = last_dap_request(requests, "launch");
    const core::Json* program = launch ? launch->arguments.find("program") : nullptr;
    const std::string expected =
        core::from_path(fs::absolute(project / "app").lexically_normal());
    check(dap.running() && workspace.debugging() && program && program->is_string() &&
              program->str() == expected,
          "显式 ${workspaceFolder}/app 绝对路径行为不变且发出 DAP launch");
    dap.stop();
  }
  {
    const fs::path project = root / "launch-explicit-relative";
    const fs::path source = project / "src" / "main.cpp";
    const fs::path target = project / "bin" / "app";
    write_file(source, "int main() { return 0; }\n");
    const std::string target_bytes = "prebuilt-relative-target\n";
    write_file(target, target_bytes);
    std::error_code time_ec;
    fs::last_write_time(target, fs::last_write_time(source) - std::chrono::seconds(5),
                        time_ec);
    write_file(project / ".vscode" / "launch.json", R"({
      "configurations": [{
        "type": "cppdbg",
        "program": "bin/app"
      }]
    })");
    RecordingProcessHost process;
    auto transport = std::make_unique<ScriptedTransport>();
    ScriptedTransport* scripted = transport.get();
    core::DapClient dap;
    dap.attach(std::move(transport));
    ui::Workspace workspace(ui::Theme{});
    workspace.set_process_host(&process);
    workspace.set_dap_client(&dap);
    workspace.open_folder(project.string());
    workspace.open_path(source.string());
    ui::KeyEvent start;
    start.key = ui::Key::F5;
    workspace.key(start);
    scripted->incoming +=
        dap_frame(dap_response(1, "initialize", "{}"));
    dap.pump();
    const auto requests = dap_requests(scripted->outgoing);
    const ScriptedDapRequest* launch = last_dap_request(requests, "launch");
    const core::Json* program = launch ? launch->arguments.find("program") : nullptr;
    const std::string expected =
        core::from_path(fs::absolute(project / "bin" / "app").lexically_normal());
    check(process.commands.empty(),
          "相对 program 比源文件旧时 F5 不启动单文件 g++ 编译");
    check(read_file(target) == target_bytes, "相对 program 目标文件内容不被覆盖");
    check(dap.running() && workspace.debugging() && program && program->is_string() &&
              program->str() == expected,
          "launch.json 相对 program 按工作区根解析为绝对路径进入 DAP launch");
    dap.stop();
  }
  {
    const fs::path project = root / "launch-explicit-relative-missing";
    const fs::path source = project / "src" / "main.cpp";
    const fs::path missing = project / "bin" / "missing-app";
    write_file(source, "int main() { return 0; }\n");
    write_file(project / ".vscode" / "launch.json", R"({
      "configurations": [{
        "type": "cppdbg",
        "program": "bin/missing-app"
      }]
    })");
    RecordingProcessHost process;
    auto transport = std::make_unique<ScriptedTransport>();
    ScriptedTransport* scripted = transport.get();
    core::DapClient dap;
    dap.attach(std::move(transport));
    ui::Workspace workspace(ui::Theme{});
    workspace.set_metrics(8, 16, 20, 15);
    workspace.resize(1280, 860);
    workspace.set_process_host(&process);
    workspace.set_dap_client(&dap);
    workspace.open_folder(project.string());
    workspace.open_path(source.string());
    ui::KeyEvent start;
    start.key = ui::Key::F5;
    workspace.key(start);
    const std::string expected =
        core::from_path(fs::absolute(missing).lexically_normal());
    PositionPainter panel_view;
    workspace.draw(panel_view);
    check(!dap.running() && process.commands.empty() &&
              scripted->outgoing.find("\"launch\"") == std::string::npos,
          "相对 program 缺失时不启动 DAP 也不触发单文件编译");
    check(painter_has_text(panel_view, "找不到可执行文件") &&
              painter_has_text(panel_view, expected),
          "相对 program 缺失时面板提示解析后的绝对路径");
    dap.stop();
  }
  {
    const fs::path project = root / "launch-explicit-relative-cwd";
    const fs::path source = project / "src" / "main.cpp";
    const fs::path target = project / "run" / "bin" / "app";
    write_file(source, "int main() { return 0; }\n");
    write_file(target, "prebuilt-cwd-target\n");
    write_file(project / ".vscode" / "launch.json", R"({
      "configurations": [{
        "type": "cppdbg",
        "program": "bin/app",
        "cwd": "${workspaceFolder}/run"
      }]
    })");
    RecordingProcessHost process;
    auto transport = std::make_unique<ScriptedTransport>();
    ScriptedTransport* scripted = transport.get();
    core::DapClient dap;
    dap.attach(std::move(transport));
    ui::Workspace workspace(ui::Theme{});
    workspace.set_metrics(8, 16, 20, 15);
    workspace.resize(1280, 860);
    workspace.set_process_host(&process);
    workspace.set_dap_client(&dap);
    workspace.open_folder(project.string());
    workspace.open_path(source.string());
    ui::KeyEvent start;
    start.key = ui::Key::F5;
    workspace.key(start);
    scripted->incoming += dap_frame(dap_response(1, "initialize", "{}"));
    dap.pump();
    const auto requests = dap_requests(scripted->outgoing);
    const ScriptedDapRequest* launch = last_dap_request(requests, "launch");
    const core::Json* program = launch ? launch->arguments.find("program") : nullptr;
    const std::string expected =
        core::from_path(fs::absolute(target).lexically_normal());
    check(process.commands.empty() && program && program->is_string() &&
              program->str() == expected,
          "launch.json 配置 cwd 时相对 program 按 cwd 解析");
    dap.stop();
  }
  {
    const fs::path project = root / "launch-python-relative";
    const fs::path source = project / "src" / "tool.py";
    write_file(source, "print('hello')\n");
    write_file(project / ".vscode" / "launch.json", R"({
      "configurations": [{
        "type": "debugpy",
        "program": "bin/tool.py"
      }]
    })");
    auto transport = std::make_unique<ScriptedTransport>();
    ScriptedTransport* scripted = transport.get();
    core::DapClient dap;
    dap.attach(std::move(transport));
    ui::Workspace workspace(ui::Theme{});
    workspace.set_dap_client(&dap);
    workspace.open_folder(project.string());
    workspace.open_path(source.string());
    ui::KeyEvent start;
    start.key = ui::Key::F5;
    workspace.key(start);
    scripted->incoming += dap_frame(dap_response(1, "initialize", "{}"));
    dap.pump();
    const auto requests = dap_requests(scripted->outgoing);
    const ScriptedDapRequest* launch = last_dap_request(requests, "launch");
    const core::Json* program = launch ? launch->arguments.find("program") : nullptr;
    const std::string expected =
        core::from_path(fs::absolute(project / "bin" / "tool.py").lexically_normal());
    check(dap.running() && program && program->is_string() && program->str() == expected,
          "非 attach 的 Python launch.json 相对 program 同样按工作区根解析");
    dap.stop();
  }
  {
    const fs::path project = root / "launch-header-program";
    const fs::path header = project / "main.h";
    const fs::path target = project / "header-app";
    write_file(header, "#pragma once\nint value();\n");
    write_file(target, "prebuilt-target-bytes\n");
    write_file(project / ".vscode" / "launch.json", R"({
      "configurations": [{
        "type": "cppdbg",
        "program": "${workspaceFolder}/header-app"
      }]
    })");
    RecordingProcessHost process;
    auto transport = std::make_unique<ScriptedTransport>();
    ScriptedTransport* scripted = transport.get();
    core::DapClient dap;
    dap.attach(std::move(transport));
    ui::Workspace workspace(ui::Theme{});
    workspace.set_process_host(&process);
    workspace.set_dap_client(&dap);
    workspace.open_folder(project.string());
    workspace.open_path(header.string());
    ui::KeyEvent start;
    start.key = ui::Key::F5;
    workspace.key(start);
    const std::string response =
        R"({"seq":1,"type":"response","request_seq":1,"command":"initialize","success":true,"body":{}})";
    scripted->incoming +=
        "Content-Length: " + std::to_string(response.size()) + "\r\n\r\n" + response;
    dap.pump();
    check(process.commands.empty() && dap.running() &&
              scripted->outgoing.find("\"launch\"") != std::string::npos &&
              scripted->outgoing.find("header-app") != std::string::npos,
          "头文件在显式 program 配置下允许 F5 启动调试");
    dap.stop();
  }
  {
    const fs::path project = root / "launch-header-no-program";
    const fs::path header = project / "main.h";
    write_file(header, "#pragma once\n");
    write_file(project / ".vscode" / "launch.json", R"({
      "configurations": [{"type": "cppdbg"}]
    })");
    RecordingProcessHost process;
    core::DapClient dap;
    dap.attach(std::make_unique<ScriptedTransport>());
    ui::Workspace workspace(ui::Theme{});
    workspace.set_process_host(&process);
    workspace.set_dap_client(&dap);
    workspace.open_folder(project.string());
    workspace.open_path(header.string());
    ui::KeyEvent start;
    start.key = ui::Key::F5;
    workspace.key(start);
    check(process.commands.empty() && !dap.running(),
          "头文件没有显式 program 配置时不启动调试");
    dap.stop();
  }
}


void test_real_clangd_quickfix(const fs::path& root) {
  if (!tool_available("clangd")) {
    std::printf("SKIP 未安装 clangd，跳过真实 quickfix 回归\n");
    return;
  }
  const fs::path project = root / "real-quickfix";
  const fs::path source = project / "bad.cpp";
  std::error_code ec;
  fs::create_directories(core::io_path(core::from_path(project)), ec);
  check(!ec && core::write_all(core::from_path(source), "int main() { int x = 0 retrun 1; }\n"),
        "真实 quickfix 用例源码写入");
  if (ec) return;
  core::LspClient client;
  client.attach(std::make_unique<platform::Subprocess>());
  ui::Workspace workspace(ui::Theme{});
  workspace.resize(1280, 860);
  workspace.set_lsp_servers(&client, nullptr);
  workspace.open_folder(project.string());
  workspace.open_path(core::from_path(source));
  for (int i = 0; i < 300; ++i) {
    client.pump();
    workspace.lsp_tick();
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
  }
  ui::KeyEvent actions;
  actions.ctrl = true;
  actions.code = '.';
  workspace.key(actions);
  for (int i = 0; i < 200; ++i) {
    client.pump();
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
  }
  PositionPainter painter;
  workspace.draw(painter);
  const bool has_quickfix = std::any_of(painter.entries.begin(), painter.entries.end(),
                                        [](const auto& entry) {
                                          return entry.text.find("insert ';'") != std::string::npos;
                                        });
  check(has_quickfix, "真实 clangd：Ctrl+. 列出 insert ';' quickfix");
  if (has_quickfix) {
    ui::KeyEvent enter;
    enter.key = ui::Key::Enter;
    workspace.key(enter);
    for (int i = 0; i < 100; ++i) {
      client.pump();
      std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    ui::KeyEvent save_key;
    save_key.ctrl = true;
    save_key.code = 's';
    workspace.key(save_key);
    check(read_file(source) == "int main() { int x = 0; retrun 1; }\n",
          "真实 clangd：应用 quickfix 后分号写回文档");
  }
  client.stop();
  platform::remove_tree(core::from_path(project));
}

void test_workspace_outline_uses_lsp(const fs::path& root) {
  const fs::path source = root / "outline-lsp.cpp";
  write_file(source, "int local_fn() { return 0; }\n");
  auto transport = std::make_unique<ScriptedTransport>();
  ScriptedTransport* scripted = transport.get();
  core::LspClient client;
  client.attach(std::move(transport));
  ui::Workspace workspace(ui::Theme{});
  workspace.resize(1280, 860);
  workspace.set_lsp_servers(&client, nullptr);
  workspace.open_path(source.string());
  workspace.toggle_outline();
  workspace.lsp_tick();
  const std::string init =
      R"({"seq":1,"type":"response","request_seq":1,"command":"initialize","success":true,"body":{"capabilities":{}}})";
  scripted->incoming += "Content-Length: " + std::to_string(init.size()) + "\r\n\r\n" + init;
  client.pump();
  PositionPainter first;
  workspace.draw(first);  // 本地大纲先出现并记录请求节流时间
  std::this_thread::sleep_for(std::chrono::milliseconds(300));
  PositionPainter second;
  workspace.draw(second);  // 超过 250ms，发 textDocument/documentSymbol
  const bool requested =
      scripted->outgoing.find("textDocument/documentSymbol") != std::string::npos;
  const std::string result =
      R"({"jsonrpc":"2.0","id":2,"result":[{"name":"lsp_symbol","kind":12,"range":{"start":{"line":0,"character":0}}}]})";
  scripted->incoming +=
      "Content-Length: " + std::to_string(result.size()) + "\r\n\r\n" + result;
  client.pump();
  PositionPainter third;
  workspace.draw(third);
  const bool shown = std::any_of(third.entries.begin(), third.entries.end(), [](const auto& entry) {
    return entry.text.find("lsp_symbol") != std::string::npos;
  });
  check(requested, "大纲在大纲视图打开后会请求 LSP documentSymbol");
  check(shown, "LSP 文档符号到达后替换大纲条目");
  client.stop();
}

void test_python_attach_dap(const fs::path& root) {
  const std::string python = test_python_command();
  if (python.empty()) {
    std::printf("SKIP 未设置 QUANTA_TEST_PYTHON，跳过 debugpy attach 回归\n");
    return;
  }
  const fs::path target = root / "attach_target.py";
  const int port = 5793;
  const std::string code =
      "import debugpy, time\n"
      "debugpy.listen(('127.0.0.1', " + std::to_string(port) + "))\n"
      "print('listening', flush=True)\n"
      "debugpy.wait_for_client()\n"
      "value = 7\n"
      "print('value', value, flush=True)\n"
      "time.sleep(20)\n";
  if (!core::write_all(core::from_path(target), code)) {
    check(false, "attach 目标脚本写入");
    return;
  }
  platform::ProcessHost debuggee;
  debuggee.start(core::shell::quote(python) + " " + core::shell::quote(core::from_path(target)));
  core::DapClient dap;
  bool ready = false;
  bool stopped = false;
  bool have_stack = false;
  int stack_line = 0;
  std::string evaluated;
  bool have_eval = false;
  bool launched = false;
  for (int attempt = 0; attempt < 50 && !launched; ++attempt) {
    dap.attach(std::make_unique<platform::TcpTransport>());
    if (dap.start_attach("127.0.0.1", port)) {
      launched = true;
      break;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(100));
  }
  check(launched, "debugpy attach：连上 listen 端口并发出 initialize");
  if (!launched) {
    debuggee.kill();
    return;
  }
  dap.on_ready = [&] {
    ready = true;
    dap.set_breakpoints(core::from_path(target), {{6, "", ""}});
    dap.configuration_done();
  };
  dap.on_stopped = [&](const std::string&, int, const std::string&) { stopped = true; };
  dap.on_stack = [&](const std::vector<core::DapFrame>& frames) {
    if (!frames.empty()) {
      stack_line = frames.front().line;
      have_stack = true;
    }
  };
  dap.on_evaluate = [&](const std::string& text) {
    evaluated = text;
    have_eval = true;
  };
  for (int i = 0; i < 500 && !(stopped && have_stack); ++i) {
    dap.pump();
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
  }
  check(ready && stopped, "debugpy attach：initialized 后 configurationDone 并在断点停下");
  check(have_stack && stack_line == 6, "debugpy attach：断点行号正确");
  dap.evaluate("value");
  for (int i = 0; i < 200 && !have_eval; ++i) {
    dap.pump();
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
  }
  check(have_eval && evaluated.find("7") != std::string::npos,
        "debugpy attach：暂停时能求值 value");
  dap.stop();
  debuggee.kill();
}

void test_launch_json_python_attach(const fs::path& root) {
  const std::string python = test_python_command();
  if (python.empty()) {
    std::printf("SKIP 未设置 QUANTA_TEST_PYTHON，跳过 launch.json attach 回归\n");
    return;
  }
  const fs::path project = root / "launch-attach";
  const fs::path source = project / "target.py";
  const int port = 5794;
  std::error_code ec;
  fs::create_directories(project / ".vscode", ec);
  const std::string code =
      "import debugpy, time\n"
      "debugpy.listen(('127.0.0.1', " + std::to_string(port) + "))\n"
      "print('listening', flush=True)\n"
      "debugpy.wait_for_client()\n"
      "print('attached', flush=True)\n"
      "time.sleep(10)\n";
  const std::string launch =
      "{\"version\":\"0.2.0\",\"configurations\":[{\"name\":\"attach\",\"type\":\"python\","
      "\"request\":\"attach\",\"connect\":{\"host\":\"127.0.0.1\",\"port\":" +
      std::to_string(port) + "}}]}";
  if (!core::write_all(core::from_path(source), code) ||
      !core::write_all(core::from_path(project / ".vscode" / "launch.json"), launch)) {
    check(false, "launch.json attach 用例写入");
    return;
  }
  platform::ProcessHost debuggee;
  debuggee.start(core::shell::quote(python) + " " + core::shell::quote(core::from_path(source)));
  std::string out;
  for (int i = 0; i < 100; ++i) {
    out += debuggee.poll();
    if (out.find("listening") != std::string::npos) break;
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
  }
  core::DapClient dap;
  ui::Workspace workspace(ui::Theme{});
  workspace.resize(1280, 860);
  workspace.set_dap_client(&dap);
  workspace.set_dap_attach(
      [](core::DapClient& client, const std::string& host, int target_port) {
        client.attach(std::make_unique<platform::TcpTransport>());
        return client.start_attach(host, target_port);
      },
      [](core::DapClient& client) { client.attach(std::make_unique<platform::Subprocess>()); });
  workspace.open_folder(project.string());
  workspace.open_path(core::from_path(source));
  workspace.debug_start_or_continue();
  check(workspace.debug_active() && dap.running(),
        "launch.json request=attach 走 Python attach 而不是 launch");
  workspace.debug_stop();
  debuggee.kill();
  fs::remove_all(core::from_path(project), ec);
}

void test_save_normalization(const fs::path& root) {
  const fs::path project = root / "save-normalize";
  std::error_code ec;
  fs::create_directories(project / ".quanta", ec);
  const fs::path source = project / "trail.cpp";
  const std::string raw = "int a = 0;  \nint b = 1;\t";
  core::write_all(core::from_path(source), raw);
  core::write_all(core::from_path(project / ".quanta" / "settings.json"),
                  "{\"trim_trailing_whitespace\":true,\"insert_final_newline\":true}");
  ui::Workspace workspace(ui::Theme{});
  workspace.resize(1280, 860);
  workspace.open_folder(project.string());
  workspace.open_path(core::from_path(source));
  ui::KeyEvent save_key;
  save_key.ctrl = true;
  save_key.code = 's';
  workspace.key(save_key);
  check(read_file(source) == "int a = 0;\nint b = 1;\n",
        "保存时删除行尾空格并补最终换行");
  core::write_all(core::from_path(source), raw);
  workspace.open_path(core::from_path(source));
  const fs::path plain_root = root / "save-normalize-plain";
  fs::create_directories(plain_root, ec);
  const fs::path plain_source = plain_root / "trail.cpp";
  core::write_all(core::from_path(plain_source), raw);
  ui::Workspace plain(ui::Theme{});
  plain.resize(1280, 860);
  plain.open_folder(plain_root.string());
  plain.open_path(core::from_path(plain_source));
  ui::KeyEvent plain_save;
  plain_save.ctrl = true;
  plain_save.code = 's';
  plain.key(plain_save);
  check(read_file(plain_source) == raw, "未开启设置时保存不改动空白");
  fs::remove_all(core::from_path(project), ec);
  fs::remove_all(core::from_path(plain_root), ec);
}

void test_format_on_save(const fs::path& root) {
  const fs::path project = root / "format-on-save";
  std::error_code ec;
  fs::create_directories(project / ".quanta", ec);
  const fs::path source = project / "fmt.cpp";
  core::write_all(core::from_path(source), "int x;\n");
  core::write_all(core::from_path(project / ".quanta" / "settings.json"),
                  "{\"format_on_save\":true}");
  ui::Workspace workspace(ui::Theme{});
  workspace.resize(1280, 860);
  workspace.set_formatter([](const std::string&, const std::string& text, int, int) {
    std::string out = text;
    const size_t at = out.find("int");
    if (at != std::string::npos) out.replace(at, 3, "INT");
    return out;
  });
  workspace.open_folder(project.string());
  workspace.open_path(core::from_path(source));
  ui::KeyEvent save_key;
  save_key.ctrl = true;
  save_key.code = 's';
  workspace.key(save_key);
  check(read_file(source) == "INT x;\n", "保存时格式化：设置开启后调用格式化器");
  fs::remove_all(core::from_path(project), ec);
}

void test_json_format_and_launch_auto_format(const fs::path& root) {
  const std::string compact = "{\"b\":2,\"a\":[1,2]}";
  const std::string pretty = "{\n  \"b\": 2,\n  \"a\": [\n    1,\n    2\n  ]\n}\n";
  {
    const fs::path project = root / "json-manual-format";
    write_file(project / "data.json", compact);
    ui::Workspace ws(ui::Theme{});
    ws.set_metrics(8, 16, 20, 15);
    ws.resize(1280, 860);
    ws.open_folder(project.string());
    ws.open_path((project / "data.json").string());
    check(ws.active_document_text() == compact && read_file(project / "data.json") == compact,
          "普通 JSON 打开时不自动格式化");
    ws.format_document();
    check(ws.active_document_text() == pretty && ws.dirty() &&
              read_file(project / "data.json") == compact,
          "普通 JSON 手动格式化使用内置 JSON 格式化器并只改内存文档");
    save(ws);
    check(read_file(project / "data.json") == pretty && !ws.dirty(),
          "保存后普通 JSON 写入格式化结果");

    write_file(project / "bad.json", "{bad");
    ws.open_path((project / "bad.json").string());
    ws.format_document();
    PositionPainter painter;
    ws.draw(painter);
    bool reported = false;
    for (const auto& entry : painter.entries)
      if (entry.text.find("JSON 格式化失败") != std::string::npos) reported = true;
    check(reported && read_file(project / "bad.json") == "{bad",
          "畸形 JSON 手动格式化报错且不改文件");
  }
  {
    // 其它 JSON 即使打开了 format_on_save 也不自动格式化。
    const fs::path project = root / "json-no-auto";
    write_file(project / ".quanta" / "settings.json", "{\"format_on_save\":true}");
    write_file(project / "other.json", compact);
    bool formatter_called = false;
    ui::Workspace ws(ui::Theme{});
    ws.set_metrics(8, 16, 20, 15);
    ws.resize(1280, 860);
    ws.set_formatter([&](const std::string&, const std::string&, int, int) {
      formatter_called = true;
      return std::string("SHOULD_NOT_APPLY");
    });
    ws.open_folder(project.string());
    ws.open_path((project / "other.json").string());
    ui::KeyEvent all;
    all.ctrl = true;
    all.code = 'a';
    ws.key(all);
    ws.text("{\"z\": 2}");
    save(ws);
    check(!formatter_called && read_file(project / "other.json") == "{\"z\": 2}",
          "其它 JSON 即使开启 format_on_save 也不会自动格式化");
  }
  {
    const fs::path project = root / "quanta-launch-format";
    const fs::path launch = project / ".quanta" / "launch.json";
    const std::string compact_launch =
        "{\"version\":\"0.2.0\",\"configurations\":[{\"name\":\"n\",\"type\":\"debugpy\","
        "\"program\":\"${workspaceFolder}/a.py\"}]}";
    write_file(launch, compact_launch);
    ui::Workspace ws(ui::Theme{});
    ws.set_metrics(8, 16, 20, 15);
    ws.resize(1280, 860);
    ws.open_folder(project.string());
    ws.open_path(launch.string());
    const std::string pretty_launch = read_file(launch);
    check(pretty_launch.find("\n  \"version\": \"0.2.0\"") != std::string::npos &&
              ws.active_document_text() == pretty_launch && !ws.dirty(),
          "打开 .quanta/launch.json 自动格式化并回写盘且不标脏");

    ui::KeyEvent all;
    all.ctrl = true;
    all.code = 'a';
    ws.key(all);
    ws.text(compact_launch);
    save(ws);
    check(read_file(launch) == pretty_launch && !ws.dirty(),
          "保存 .quanta/launch.json 时自动格式化为可读缩进");

    const fs::path legacy = project / ".vscode" / "launch.json";
    write_file(legacy, "{\"configurations\":[]}");
    ws.open_path(legacy.string());
    check(ws.active_document_text() == "{\"configurations\":[]}" &&
              read_file(legacy) == "{\"configurations\":[]}",
          "旧 .vscode/launch.json 打开时不自动格式化");
  }
}

void test_workspace_file_symbols_uses_lsp(const fs::path& root) {
  const fs::path source = root / "symbols-lsp.cpp";
  write_file(source, "int local_fn() { return 0; }\n");
  auto transport = std::make_unique<ScriptedTransport>();
  ScriptedTransport* scripted = transport.get();
  core::LspClient client;
  client.attach(std::move(transport));
  ui::Workspace workspace(ui::Theme{});
  workspace.resize(1280, 860);
  workspace.set_lsp_servers(&client, nullptr);
  workspace.open_path(source.string());
  workspace.lsp_tick();
  const std::string init =
      R"({"seq":1,"type":"response","request_seq":1,"command":"initialize","success":true,"body":{"capabilities":{}}})";
  scripted->incoming += "Content-Length: " + std::to_string(init.size()) + "\r\n\r\n" + init;
  client.pump();
  ui::KeyEvent key;
  key.ctrl = true;
  key.shift = true;
  key.code = 'o';
  workspace.key(key);
  const bool requested =
      scripted->outgoing.find("textDocument/documentSymbol") != std::string::npos;
  const std::string result =
      R"({"jsonrpc":"2.0","id":2,"result":[{"name":"lsp_symbol","kind":12,"range":{"start":{"line":0,"character":0}}}]})";
  scripted->incoming +=
      "Content-Length: " + std::to_string(result.size()) + "\r\n\r\n" + result;
  client.pump();
  PositionPainter painter;
  workspace.draw(painter);
  const bool shown = std::any_of(painter.entries.begin(), painter.entries.end(), [](const auto& entry) {
    return entry.text.find("lsp_symbol") != std::string::npos;
  });
  check(requested, "Ctrl+Shift+O 会优先请求 LSP documentSymbol");
  check(shown, "LSP 文档符号到达后用于文件符号选择器");
  client.stop();
}

void test_debug_configuration_picker(const fs::path& root) {
  const fs::path project = root / "debug-config-picker";
  const fs::path source = project / "main.py";
  write_file(source, "print('picker')\n");
  write_file(project / ".vscode" / "launch.json", R"({
    "configurations": [
      {"name":"first","type":"debugpy","program":"${workspaceFolder}/first-target.py","args":["first-arg"]},
      {"name":"second","type":"debugpy","program":"${workspaceFolder}/second-target.py","args":["second-arg"]}
    ]
  })");
  auto transport = std::make_unique<ScriptedTransport>();
  ScriptedTransport* scripted = transport.get();
  core::DapClient dap;
  dap.attach(std::move(transport));
  ui::Workspace workspace(ui::Theme{});
  workspace.set_dap_client(&dap);
  workspace.open_folder(project.string());
  workspace.open_path(source.string());
  workspace.choose_debug_configuration();
  PositionPainter list_painter;
  workspace.draw(list_painter);
  const auto has_entry = [&](const std::string& text) {
    return std::any_of(list_painter.entries.begin(), list_painter.entries.end(),
                       [&](const auto& entry) { return entry.text.find(text) != std::string::npos; });
  };
  check(has_entry("first") && has_entry("second"), "选择调试配置列出 launch.json 的全部配置");
  ui::KeyEvent down;
  down.key = ui::Key::Down;
  workspace.key(down);
  ui::KeyEvent enter;
  enter.key = ui::Key::Enter;
  workspace.key(enter);
  const std::string response =
      R"({"seq":1,"type":"response","request_seq":1,"command":"initialize","success":true,"body":{}})";
  scripted->incoming += "Content-Length: " + std::to_string(response.size()) + "\r\n\r\n" + response;
  dap.pump();
  check(scripted->outgoing.find("second-target.py") != std::string::npos &&
            scripted->outgoing.find("second-arg") != std::string::npos &&
            scripted->outgoing.find("first-target.py") == std::string::npos,
        "选择配置后 F5 使用该配置而不是第一个");
  dap.stop();
}

void test_launch_env_file(const fs::path& root) {
  const fs::path project = root / "launch-env";
  const fs::path source = project / "main.py";
  write_file(source, "print('env')\n");
  write_file(project / ".env", "FROM_FILE=file\nSHARED=file\n");
  write_file(project / ".vscode" / "launch.json", R"({
    "configurations": [{
      "type": "debugpy",
      "program": "${workspaceFolder}/main.py",
      "envFile": "${workspaceFolder}/.env",
      "env": {"EXTRA": "object"}
    }]
  })");
  auto transport = std::make_unique<ScriptedTransport>();
  ScriptedTransport* scripted = transport.get();
  core::DapClient dap;
  dap.attach(std::move(transport));
  ui::Workspace workspace(ui::Theme{});
  workspace.set_dap_client(&dap);
  workspace.open_folder(project.string());
  workspace.open_path(source.string());
  ui::KeyEvent start;
  start.key = ui::Key::F5;
  workspace.key(start);
  const std::string response =
      R"({"seq":1,"type":"response","request_seq":1,"command":"initialize","success":true,"body":{}})";
  scripted->incoming += "Content-Length: " + std::to_string(response.size()) + "\r\n\r\n" + response;
  dap.pump();
  const std::string& out = scripted->outgoing;
  check(out.find("\"env\"") != std::string::npos && out.find("FROM_FILE") != std::string::npos &&
            out.find("SHARED") != std::string::npos && out.find("EXTRA") != std::string::npos &&
            out.find("\"file\"") != std::string::npos,
        "launch.json envFile 变量与 env 覆盖进入 DAP 启动请求");
  dap.stop();
}

void test_launch_language_selection(const fs::path& root) {
  const fs::path project = root / "launch-language";
  const fs::path cpp = project / "main.cpp";
  const fs::path python = project / "main.py";
  const fs::path target = project / "cpp-target.exe";
  write_file(cpp, "int main() {}\n");
  write_file(python, "print('debug')\n");
  write_file(target, "test target\n");
  std::error_code time_ec;
  fs::last_write_time(target, fs::last_write_time(cpp) + std::chrono::seconds(2), time_ec);
  write_file(project / ".vscode" / "launch.json", R"({
    "configurations": [
      {"name":"Python","type":"debugpy","program":"${workspaceFolder}/python-target.py","args":["python-arg"]},
      {"name":"C++","type":"cppdbg","program":"${workspaceFolder}/cpp-target.exe","args":["cpp-arg"]}
    ]
  })");
  auto launch = [&](const fs::path& source, const std::string& expected,
                    const std::string& rejected) {
    auto transport = std::make_unique<ScriptedTransport>();
    ScriptedTransport* scripted = transport.get();
    core::DapClient dap;
    dap.attach(std::move(transport));
    ui::Workspace workspace(ui::Theme{});
    workspace.set_dap_client(&dap);
    workspace.open_path(source.string());
    ui::KeyEvent start;
    start.key = ui::Key::F5;
    workspace.key(start);
    const std::string response =
        R"({"seq":1,"type":"response","request_seq":1,"command":"initialize","success":true,"body":{}})";
    scripted->incoming += "Content-Length: " + std::to_string(response.size()) + "\r\n\r\n" + response;
    dap.pump();
    const bool matched = scripted->outgoing.find(expected) != std::string::npos &&
                         scripted->outgoing.find(rejected) == std::string::npos;
    if (!matched) std::fprintf(stderr, "     多配置 DAP 请求=[%s]\n", scripted->outgoing.c_str());
    dap.stop();
    return matched;
  };
  check(launch(cpp, "cpp-target.exe", "python-target.py") &&
            launch(cpp, "cpp-arg", "python-arg"),
        "C++ 调试从多配置 launch.json 选择 cppdbg");
  check(launch(python, "python-target.py", "cpp-target.exe") &&
            launch(python, "python-arg", "cpp-arg"),
        "Python 调试从多配置 launch.json 选择 debugpy");
}

void test_launch_unicode_workspace_path(const fs::path& root) {
  const char* active_locale = std::setlocale(LC_ALL, nullptr);
  const std::string previous_locale = active_locale ? active_locale : "";
  std::setlocale(LC_ALL, "");  // 与真实 Win32 入口一致，覆盖窄字符路径转换环境。
  const fs::path project = root / core::to_path("调试 工作区");
  const fs::path source = project / "main.py";
  write_file(source, "print('debug')\n");
  write_file(project / ".vscode" / "launch.json", R"({
    "configurations":[{"type":"debugpy","program":"${workspaceFolder}/main.py"}]
  })");
  auto transport = std::make_unique<ScriptedTransport>();
  ScriptedTransport* scripted = transport.get();
  core::DapClient dap;
  dap.attach(std::move(transport));
  ui::Workspace workspace(ui::Theme{});
  workspace.set_dap_client(&dap);
  workspace.open_folder(core::from_path(project));
  workspace.open_path(core::from_path(source));
  ui::KeyEvent start;
  start.key = ui::Key::F5;
  workspace.key(start);
  const std::string response =
      R"({"seq":1,"type":"response","request_seq":1,"command":"initialize","success":true,"body":{}})";
  scripted->incoming += "Content-Length: " + std::to_string(response.size()) + "\r\n\r\n" + response;
  dap.pump();
  const std::string expected = core::Json(core::from_path(source)).dump();
  const bool matched = scripted->outgoing.find(expected) != std::string::npos;
  if (!matched) std::fprintf(stderr, "     中文工作区 DAP 请求=[%s]\n", scripted->outgoing.c_str());
  check(matched, "debugpy 收到中文工作区下的完整 program 路径");
  dap.stop();
  if (!previous_locale.empty()) std::setlocale(LC_ALL, previous_locale.c_str());
}

void test_prelaunch_task(const fs::path& root) {
  const fs::path project = root / "prelaunch";
  const fs::path source = project / "main.py";
  write_file(source, "print('debug')\n");
  const std::string python(core::shell::kPython);
  write_file(project / ".vscode" / "launch.json", R"({
    "configurations": [{
      "type":"debugpy", "program":"${workspaceFolder}/main.py", "preLaunchTask":"prepare"
    }]
  })");
  write_file(project / ".vscode" / "tasks.json",
             "{\"tasks\":[{\"label\":\"prepare\",\"command\":\"" + python +
                 "\",\"args\":[\"-c\",\"import os;open('prepared.txt','w',encoding='utf-8').write(os.environ[\\\"PREPARE_VALUE\\\"])\"],"
                 "\"options\":{\"cwd\":\"${workspaceFolder}\",\"env\":{\"PREPARE_VALUE\":\"ready\"}}}]}");
  {
    platform::ProcessHost process;
    core::DapClient dap;
    dap.attach(std::make_unique<ScriptedTransport>());
    ui::Workspace workspace(ui::Theme{});
    workspace.set_process_host(&process);
    workspace.set_dap_client(&dap);
    workspace.open_folder(project.string());
    workspace.open_path(source.string());
    ui::KeyEvent start;
    start.key = ui::Key::F5;
    workspace.key(start);
    check(process.running() && !dap.running() && !fs::exists(project / "prepared.txt"),
          "F5 先执行 preLaunchTask 而不是直接启动 DAP");
    for (int i = 0; i < 1000 && process.running(); ++i) {
      workspace.poll_process();
      std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    workspace.poll_process();
    check(dap.running() && read_file(project / "prepared.txt") == "ready",
          "preLaunchTask 真实成功且环境变量正确后才启动 DAP");
    dap.stop();
  }
  {
    RecordingProcessHost process;
    core::DapClient dap;
    dap.attach(std::make_unique<ScriptedTransport>());
    ui::Workspace workspace(ui::Theme{});
    workspace.set_process_host(&process);
    workspace.set_dap_client(&dap);
    workspace.open_folder(project.string());
    workspace.open_path(source.string());
    ui::KeyEvent start;
    start.key = ui::Key::F5;
    workspace.key(start);
    process.exit_code = 9;
    workspace.poll_process();
    check(!dap.running() && process.commands.size() == 1,
          "preLaunchTask 失败不会启动 DAP");
    workspace.key(start);
    check(process.commands.size() == 2,
          "preLaunchTask 失败后重试不会错误跳过任务");
    dap.stop();
  }
  {
    const fs::path cpp = project / "main.cpp";
    write_file(cpp, "int main() { return 0; }\n");
    write_file(project / ".vscode" / "launch.json", R"({
      "configurations": [{
        "type":"cppdbg", "program":"${workspaceFolder}/not-built.exe", "preLaunchTask":"prepare"
      }]
    })");
    write_file(project / ".vscode" / "tasks.json",
               R"({"tasks":[{"label":"prepare","command":"prepare-command"}]})");
    RecordingProcessHost process;
    core::DapClient dap;
    dap.attach(std::make_unique<ScriptedTransport>());
    ui::Workspace workspace(ui::Theme{});
    workspace.set_process_host(&process);
    workspace.set_dap_client(&dap);
    workspace.open_folder(project.string());
    workspace.open_path(cpp.string());
    ui::KeyEvent start;
    start.key = ui::Key::F5;
    workspace.key(start);
    process.exit_code = 0;
    workspace.poll_process();
    PositionPainter painter;
    workspace.draw(painter);
    bool missing_hint = false;
    bool prelaunch_hint = false;
    for (const auto& entry : painter.entries) {
      if (entry.text.find("找不到可执行文件") != std::string::npos) missing_hint = true;
      if (entry.text.find("preLaunchTask") != std::string::npos) prelaunch_hint = true;
    }
    check(process.commands.size() == 1 && !dap.running() && missing_hint && prelaunch_hint,
          "preLaunchTask 后显式 program 仍缺失时明确提示且不自动编译");
    write_file(project / "not-built.exe", "test binary\n");
    workspace.key(start);
    process.exit_code = 0;
    workspace.poll_process();
    check(dap.running() && process.commands.size() == 2 &&
              process.commands.front().find("prepare-command") != std::string::npos,
          "preLaunchTask 后目标就绪才启动调试且不会重复执行任务");
    dap.stop();
  }
}

void test_task_dependencies(const fs::path& root) {
  const fs::path project = root / "task-dependencies";
  const std::string python(core::shell::kPython);
  auto append_task = [&](const std::string& label, const std::string& value) {
    return std::string("{\"label\":\"") + label + "\",\"command\":\"" + python +
           "\",\"args\":[\"-c\",\"open('chain.txt','a',encoding='utf-8').write('" + value +
           ";')\"]}";
  };
  const std::string tasks =
      "{\"tasks\":["
      "{\"label\":\"build\",\"dependsOrder\":\"sequence\",\"dependsOn\":[\"first\",\"second\"]},"
      "{\"label\":\"first\",\"dependsOn\":\"setup\",\"command\":\"" + python +
      "\",\"args\":[\"-c\",\"open('chain.txt','a',encoding='utf-8').write('A;')\"]},"
      "{\"label\":\"second\",\"dependsOn\":[\"setup\"],\"command\":\"" + python +
      "\",\"args\":[\"-c\",\"open('chain.txt','a',encoding='utf-8').write('B;')\"]}," +
      append_task("setup", "S") + "]}";
  write_file(project / ".vscode" / "tasks.json", tasks);
  {
    platform::ProcessHost process;
    ui::Workspace workspace(ui::Theme{});
    workspace.set_process_host(&process);
    workspace.open_folder(project.string());
    ui::KeyEvent run;
    run.ctrl = true;
    run.shift = true;
    run.code = 'b';
    workspace.key(run);
    ui::KeyEvent enter;
    enter.key = ui::Key::Enter;
    workspace.key(enter);
    for (int i = 0; i < 1000; ++i) {
      workspace.poll_process();
      if (!process.running() && read_file(project / "chain.txt") == "S;A;B;") break;
      std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    workspace.poll_process();
    check(read_file(project / "chain.txt") == "S;A;B;",
          "顺序 dependsOn 按依赖优先执行且共享依赖只运行一次");
  }
  {
    write_file(project / ".vscode" / "tasks.json", R"({
      "tasks":[
        {"label":"root","command":"root-command","dependsOn":"a"},
        {"label":"a","command":"a-command","dependsOn":"root"}
      ]
    })");
    RecordingProcessHost process;
    ui::Workspace workspace(ui::Theme{});
    workspace.set_process_host(&process);
    workspace.open_folder(project.string());
    ui::KeyEvent run;
    run.ctrl = true;
    run.shift = true;
    run.code = 'b';
    workspace.key(run);
    ui::KeyEvent enter;
    enter.key = ui::Key::Enter;
    workspace.key(enter);
    PositionPainter painter;
    workspace.draw(painter);
    check(process.commands.empty() &&
              std::any_of(painter.entries.begin(), painter.entries.end(), [](const auto& entry) {
                return entry.text.find("循环依赖") != std::string::npos;
              }),
          "循环任务依赖明确报错且不启动任何进程");
  }
  {
    write_file(project / ".vscode" / "tasks.json", R"({
      "tasks":[
        {"label":"root","command":"root-command","dependsOrder":"parallel","dependsOn":["a","b"]},
        {"label":"a","command":"a-command"},
        {"label":"b","command":"b-command"}
      ]
    })");
    RecordingProcessHost process;
    ui::Workspace workspace(ui::Theme{});
    workspace.resize(1280, 860);
    workspace.set_process_host(&process);
    workspace.open_folder(project.string());
    ui::KeyEvent run;
    run.ctrl = true;
    run.shift = true;
    run.code = 'b';
    workspace.key(run);
    ui::KeyEvent enter;
    enter.key = ui::Key::Enter;
    workspace.key(enter);
    // 没注入并行宿主：退化为顺序执行，仍要明确提示。
    int guard = 0;
    while (process.commands.size() < 3 && guard++ < 10) {
      process.exit_code = 0;
      workspace.poll_process();
    }
    const auto ran = [&](const char* text) {
      return std::any_of(process.commands.begin(), process.commands.end(),
                         [&](const std::string& command) {
                           return command.find(text) != std::string::npos;
                         });
    };
    check(process.commands.size() == 3 && ran("a-command") && ran("b-command") &&
              ran("root-command") && process.commands[0].find("a-command") != std::string::npos &&
              process.commands[1].find("b-command") != std::string::npos &&
              process.commands[2].find("root-command") != std::string::npos,
          "没有并行宿主时 parallel 依赖按声明顺序执行");
    PositionPainter painter;
    workspace.draw(painter);
    check(std::any_of(painter.entries.begin(), painter.entries.end(), [](const auto& entry) {
            return entry.text.find("parallel 依赖改为顺序执行") != std::string::npos;
          }),
          "parallel 退化为顺序执行时有明确提示");
  }
}

class RecordingHostPool {
 public:
  std::unique_ptr<ui::ProcessHost> create() {
    auto host = std::make_unique<PoolHost>(this);
    hosts_.push_back(host.get());
    return host;
  }
  void start(const std::string& command) { commands_.push_back(command); }
  const std::vector<std::string>& commands() const { return commands_; }
  bool has_command(const std::string& command) const {
    return std::find(commands_.begin(), commands_.end(), command) != commands_.end();
  }
  void poll_all(int exit_code) {
    for (PoolHost* host : hosts_) {
      if (host->running()) host->exit_code = exit_code;
    }
  }

 private:
  class PoolHost : public ui::ProcessHost {
   public:
    explicit PoolHost(RecordingHostPool* pool) : pool_(pool) {}
    void start(const std::string& command) override {
      pool_->start(command);
      alive_ = true;
      exit_code = -1;
    }
    bool running() const override { return alive_; }
    std::string take_output() override { return {}; }
    int poll() override {
      if (exit_code >= 0) alive_ = false;
      return exit_code;
    }
    void kill() override { alive_ = false; }
    int fd() const override { return -1; }
    void write(std::string_view) override {}
    int exit_code = -1;

   private:
    RecordingHostPool* pool_ = nullptr;
    bool alive_ = false;
  };
  std::vector<PoolHost*> hosts_;
  std::vector<std::string> commands_;
};

void test_task_parallel_execution(const fs::path& root) {
  const fs::path project = root / "task-parallel";
  const std::string python(core::shell::kPython);
  const std::string write_time = "import time;time.sleep(0.7);open('";
  auto worker = [&](const std::string& file) {
    return std::string("\"command\":\"") + python + "\",\"args\":[\"-c\",\"" + write_time + file +
           ".txt','w').write(str(time.time()))\"]";
  };
  write_file(project / ".vscode" / "tasks.json",
             "{\"tasks\":["
             "{\"label\":\"all\",\"dependsOrder\":\"parallel\",\"dependsOn\":[\"slow-a\",\"slow-b\"],"
             "\"command\":\"" +
                 python +
                 "\",\"args\":[\"-c\",\"open('done.txt','w').write('R')\"]},"
                 "{\"label\":\"slow-a\"," +
                 worker("a") +
                 "},"
                 "{\"label\":\"slow-b\"," +
                 worker("b") + "}]}");
  platform::ProcessHost process;
  ui::Workspace workspace(ui::Theme{});
  workspace.set_process_host(&process);
  workspace.process_host_factory = [] {
    return std::unique_ptr<ui::ProcessHost>(new platform::ProcessHost());
  };
  workspace.open_folder(project.string());
  ui::KeyEvent run;
  run.ctrl = true;
  run.shift = true;
  run.code = 'b';
  workspace.key(run);
  ui::KeyEvent enter;
  enter.key = ui::Key::Enter;
  workspace.key(enter);
  for (int i = 0; i < 1500; ++i) {
    workspace.poll_process();
    if (!workspace.process_running() && fs::exists(project / "done.txt")) break;
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
  }
  workspace.poll_process();
  const std::string a = read_file(project / "a.txt");
  const std::string b = read_file(project / "b.txt");
  check(!a.empty() && !b.empty(), "并行依赖都执行完成");
  double ta = 0;
  double tb = 0;
  try {
    ta = std::stod(a);
    tb = std::stod(b);
  } catch (const std::exception&) {
  }
  check(ta > 0 && tb > 0 && std::abs(ta - tb) < 0.5,
        "两个依赖确实同时启动（完成时间差 < 0.5s）");
  check(read_file(project / "done.txt") == "R", "并行依赖全部成功后才执行主任务");

  // 任一依赖失败：主任务不能启动，面板给出失败信息。
  write_file(project / ".vscode" / "tasks.json", R"({
    "tasks":[
      {"label":"all","dependsOrder":"parallel","dependsOn":["ok","bad"],
       "command":"root-command"},
      {"label":"ok","command":"ok-command"},
      {"label":"bad","command":"bad-command"}
    ]
  })");
  RecordingHostPool pool;
  ui::Workspace failing(ui::Theme{});
  failing.set_process_host(&process);
  failing.process_host_factory = [&pool] { return pool.create(); };
  failing.open_folder(project.string());
  failing.key(run);
  failing.key(enter);
  // 两个依赖都以 1 退出：并行组失败，主任务不应启动。
  pool.poll_all(1);
  for (int i = 0; i < 20; ++i) failing.poll_process();
  check(pool.commands().size() == 2 && !pool.has_command("root-command"),
        "并行依赖失败时主任务不启动");
}


void test_task_inputs_and_env_file(const fs::path& root) {
  const fs::path project = root / "task-inputs";
  write_file(project / ".env", "# envFile 注释\nFROM_FILE=file\nSHARED=file\n");
  write_file(project / ".vscode" / "tasks.json", R"({
    "version": "2.0.0",
    "inputs": [
      {"id": "target", "type": "promptString", "description": "输入目标名"},
      {"id": "mode", "type": "pickString", "description": "选择模式", "options": ["one", "two"]}
    ],
    "tasks": [
      {"label": "ask", "command": "echo", "args": ["${input:target}"],
       "options": {"envFile": "${workspaceFolder}/.env", "env": {"EXTRA": "object"}}},
      {"label": "pick", "command": "echo", "args": ["${input:mode}"]}
    ]
  })");
  {
    RecordingProcessHost process;
    ui::Workspace workspace(ui::Theme{});
    workspace.resize(1280, 860);
    workspace.set_process_host(&process);
    workspace.open_folder(project.string());
    ui::KeyEvent run;
    run.ctrl = true;
    run.shift = true;
    run.code = 'b';
    workspace.key(run);
    ui::KeyEvent enter;
    enter.key = ui::Key::Enter;
    workspace.key(enter);  // 选第一个任务 ask，弹出 promptString
    workspace.text("chosen");
    workspace.key(enter);
    const std::string command = process.commands.empty() ? std::string() : process.commands[0];
    check(command.find("chosen") != std::string::npos, "promptString 输入值替换 ${input:target}");
    check(command.find("FROM_FILE") != std::string::npos &&
              command.find("SHARED") != std::string::npos,
          "任务 options.envFile 的变量进入命令环境");
    check(command.find("EXTRA") != std::string::npos, "options.env 覆盖/追加环境变量");
  }
  {
    // 只留 pick 任务，保证 Enter 直接选中它。
    write_file(project / ".vscode" / "tasks.json", R"({
      "version": "2.0.0",
      "inputs": [{"id": "mode", "type": "pickString", "description": "选择模式",
                  "options": ["one", "two"]}],
      "tasks": [{"label": "pick", "command": "echo", "args": ["${input:mode}"]}]
    })");
    RecordingProcessHost process;
    ui::Workspace workspace(ui::Theme{});
    workspace.resize(1280, 860);
    workspace.set_process_host(&process);
    workspace.open_folder(project.string());
    ui::KeyEvent run;
    run.ctrl = true;
    run.shift = true;
    run.code = 'b';
    workspace.key(run);
    ui::KeyEvent enter;
    enter.key = ui::Key::Enter;
    workspace.key(enter);  // 选任务 pick，打开 pickString
    workspace.key(enter);  // 选中第一项 one
    const std::string command = process.commands.empty() ? std::string() : process.commands[0];
    check(command.find("one") != std::string::npos, "pickString 选项替换 ${input:mode}");
  }
}

void test_invalid_launch_json(const fs::path& root) {
  const fs::path project = root / "invalid-launch";
  const fs::path source = project / "main.cpp";
  write_file(source, "int main() {}\n");
  write_file(project / ".vscode" / "launch.json", "{\"configurations\":[}");
  core::DapClient dap;
  dap.attach(std::make_unique<ScriptedTransport>());
  ui::Workspace workspace(ui::Theme{});
  workspace.set_dap_client(&dap);
  workspace.open_path(source.string());
  ui::KeyEvent start;
  start.key = ui::Key::F5;
  workspace.key(start);
  PositionPainter painter;
  workspace.draw(painter);
  check(!dap.running() &&
            std::any_of(painter.entries.begin(), painter.entries.end(), [](const auto& entry) {
              return entry.text.find("launch.json 解析失败") != std::string::npos;
            }),
        "无效 launch.json 明确报错且不会误启动默认目标");
  dap.stop();
}

void test_task_working_directory(const fs::path& root) {
  const fs::path project = root / "task-cwd";
  const fs::path target = project / "child";
  fs::create_directories(target);
  const std::string python(core::shell::kPython);
  write_file(project / "active.py", "print('active')\n");
  write_file(project / ".vscode" / "tasks.json",
             "{\"tasks\":[{\"label\":\"cwd\",\"command\":\"" + python +
                 "\",\"args\":[\"-c\",\"import os,sys;open('result.txt','w',encoding='utf-8').write(os.getcwd()+os.linesep+os.environ[\\\"QUANTA_TASK_TEST\\\"]+os.linesep+'|'.join(sys.argv[1:]))\",\"${fileBasename}\",\"${fileBasenameNoExtension}\",\"${fileExtname}\",\"${workspaceFolderBasename}\",\"${fileDirname}\"],"
                 "\"options\":{\"cwd\":\"${workspaceFolder}/child\",\"env\":{\"QUANTA_TASK_TEST\":\"环境正常\"}}}]}");
  platform::ProcessHost process;
  ui::Workspace workspace(ui::Theme{});
  workspace.set_process_host(&process);
  workspace.open_folder(project.string());
  workspace.open_path((project / "active.py").string());
  ui::KeyEvent run;
  run.ctrl = true;
  run.shift = true;
  run.code = 'b';
  workspace.key(run);
  ui::KeyEvent enter;
  enter.key = ui::Key::Enter;
  workspace.key(enter);
  std::string process_output;
  for (int i = 0; i < 1000 && process.running(); ++i) {
    process_output += process.take_output();
    process.poll();
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
  }
  process.poll();
  process_output += process.take_output();
  std::string actual = read_file(target / "result.txt");
  actual.erase(std::remove(actual.begin(), actual.end(), '\r'), actual.end());
  const size_t newline = actual.find('\n');
  const std::string actual_dir = actual.substr(0, newline);
  const std::string expected = "\n环境正常\nactive.py|active|.py|task-cwd|" + project.string();
  std::error_code path_ec;
  if (newline == std::string::npos || actual.substr(newline) != expected) {
    std::fprintf(stderr, "     任务环境实际输出=[%s]，进程输出=[%s]\n", actual.c_str(),
                 process_output.c_str());
    std::fprintf(stderr, "     环境值字节=");
    if (newline != std::string::npos)
      for (const unsigned char c : actual.substr(newline)) std::fprintf(stderr, "%02X", c);
    std::fprintf(stderr, "\n");
  }
  check(newline != std::string::npos && !actual_dir.empty() &&
            fs::equivalent(core::to_path(actual_dir), target, path_ec) && !path_ec &&
            actual.substr(newline) == expected && !fs::exists(project / "result.txt"),
        "VS Code 任务工作目录、环境和常用路径变量在真实子进程中生效");
}

void test_process_lifecycle(const fs::path& root) {
  const fs::path source = root / "cancel-build.cpp";
  const fs::path python = root / "after-cancel.py";
  write_file(source, "int main() { return 0; }\n");
  write_file(python, "print('after cancel')\n");
  {
    RecordingProcessHost process;
    core::DapClient dap;
    dap.attach(std::make_unique<ScriptedTransport>());
    ui::Workspace workspace(ui::Theme{});
    workspace.set_process_host(&process);
    workspace.set_dap_client(&dap);
    workspace.open_path(source.string());
    ui::KeyEvent start;
    start.key = ui::Key::F5;
    workspace.key(start);
    check(process.commands.size() == 1 && process.alive, "调试预编译测试启动");
    workspace.stop_process();
    workspace.open_path(python.string());
    ui::KeyEvent run;
    run.ctrl = true;
    run.key = ui::Key::F5;
    workspace.key(run);
    process.exit_code = 0;
    workspace.poll_process();
    check(process.commands.size() == 2 && !dap.running(),
          "停止调试预编译后普通任务退出不会误启动调试");
    dap.stop();
  }
  {
    RecordingProcessHost process;
    ui::Workspace workspace(ui::Theme{});
    workspace.set_process_host(&process);
    workspace.open_path(python.string());
    workspace.text("# unsaved\n");
    process.start("already running");
    ui::KeyEvent run;
    run.ctrl = true;
    run.key = ui::Key::F5;
    workspace.key(run);
    PositionPainter painter;
    workspace.draw(painter);
    check(process.commands.size() == 1 &&
              read_file(python).find("# unsaved") == std::string::npos &&
              std::any_of(painter.entries.begin(), painter.entries.end(), [](const auto& entry) {
                return entry.text.find("已有命令仍在运行") != std::string::npos;
              }),
          "已有命令运行时不会清输出或重复启动当前文件");
  }
  {
    write_file(root / ".vscode" / "tasks.json",
               R"({"tasks":[{"label":"second","command":"second-command"}]})");
    RecordingProcessHost process;
    ui::Workspace workspace(ui::Theme{});
    workspace.set_process_host(&process);
    workspace.open_folder(root.string());
    process.start("already running");
    ui::KeyEvent run;
    run.ctrl = true;
    run.shift = true;
    run.code = 'b';
    workspace.key(run);
    ui::KeyEvent enter;
    enter.key = ui::Key::Enter;
    workspace.key(enter);
    check(process.commands.size() == 1 && process.commands.front() == "already running",
          "已有命令运行时任务选择不会启动第二个进程");
  }
}

void test_program_streaming_output(const fs::path& root) {
#ifndef _WIN32
  if (!tool_available("g++")) {
    std::printf("SKIP 未安装 g++，跳过程序实时输出回归\n");
    return;
  }
  const fs::path src = root / "stream-output.cpp";
  const fs::path exe = root / "stream-output";
  write_file(src,
             "#include <cstdio>\n"
             "#include <chrono>\n"
             "#include <thread>\n"
             "int main() {\n"
             "  char buf[64];\n"
             "  std::sprintf(buf, \"FIRST_LINE\");\n"
             "  std::printf(\"%s\\n\", buf);\n"
             "  std::this_thread::sleep_for(std::chrono::milliseconds(700));\n"
             "  std::printf(\"SECOND_LINE\\n\");\n"
             "  return 0;\n"
             "}\n");
  const platform::ExecResult build = platform::exec(
      "g++ -std=c++20 -O0 " + core::shell::quote(core::from_path(src)) + " -o " +
      core::shell::quote(core::from_path(exe)));
  if (build.code != 0) {
    std::printf("SKIP g++ 无法编译实时输出回归程序\n");
    return;
  }
  platform::ProcessHost host;
  host.start(core::shell::quote(core::from_path(exe)));
  const auto started = std::chrono::steady_clock::now();
  bool first_while_running = false;
  bool saw_second = false;
  int code = -1;
  for (int i = 0; i < 250; ++i) {
    const std::string out = host.take_output();
    if (out.find("FIRST_LINE") != std::string::npos && !saw_second)
      first_while_running = host.running();
    if (out.find("SECOND_LINE") != std::string::npos) saw_second = true;
    code = host.poll();
    if (code >= 0) break;
    if (std::chrono::steady_clock::now() - started > std::chrono::seconds(5)) break;
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
  }
  const std::string tail = host.take_output();
  if (tail.find("FIRST_LINE") != std::string::npos && !saw_second)
    first_while_running = host.running();
  if (tail.find("SECOND_LINE") != std::string::npos) saw_second = true;
  if (code < 0) {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(3);
    while (code < 0 && std::chrono::steady_clock::now() < deadline) {
      const std::string more = host.take_output();
      if (more.find("SECOND_LINE") != std::string::npos) saw_second = true;
      code = host.poll();
      std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    const std::string final_out = host.take_output();
    if (final_out.find("FIRST_LINE") != std::string::npos && !saw_second)
      first_while_running = host.running();
    if (final_out.find("SECOND_LINE") != std::string::npos) saw_second = true;
  }
  if (code < 0) host.kill();
  check(first_while_running && saw_second && code == 0,
        "程序 stdout 无缓冲：FIRST_LINE 在进程退出前就实时进入输出，SECOND_LINE 随后到达");
#endif
}

void test_python_run_and_repl(const fs::path& root) {
  if (!python_available()) { std::printf("SKIP 未安装 python，跳过 Python 运行/REPL 回归\n"); return; }
  const fs::path source = root / "python-run.py";
  const fs::path cwd_source = root / "python-cwd.py";
  write_file(source, "value = 1\nprint('PYTHON_RUN_OK')\n");
  write_file(cwd_source,
             "from pathlib import Path\n"
             "Path('python-relative-result.txt').write_text('ok', encoding='utf-8')\n"
             "print('PYTHON_RUN_OK')\n"
             "print('中文输出')\n");
  {
    RecordingProcessHost repl;
    ui::Workspace workspace(ui::Theme{});
    workspace.set_repl_host(&repl);
    workspace.open_path(source.string());
    ui::KeyEvent send;
    send.ctrl = true;
    send.alt = true;
    send.key = ui::Key::Enter;
    workspace.key(send);
    check(repl.input == "value = 1\n", "REPL 无选区时发送当前行");
    check(!repl.commands.empty() &&
              repl.commands.front().find("PYTHONIOENCODING") != std::string::npos,
          "REPL 解释器声明 UTF-8 输出，不依赖系统代码页");
    ui::KeyEvent all;
    all.ctrl = true;
    all.code = 'a';
    workspace.key(all);
    workspace.key(send);
    check(repl.input.find("exec(\"value = 1\\nprint('PYTHON_RUN_OK')\\n\")\n") !=
              std::string::npos,
          "REPL 多行选区通过 exec 保留缩进和换行");
  }
  {
    platform::ProcessHost process;
    ui::Workspace workspace(ui::Theme{});
    workspace.set_process_host(&process);
    workspace.open_path(cwd_source.string());
    ui::KeyEvent run;
    run.ctrl = true;
    run.key = ui::Key::F5;
    workspace.key(run);
    std::string output;
    for (int i = 0; i < 1000 && process.running(); ++i) {
      output += process.take_output();
      process.poll();
      std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    process.poll();
    output += process.take_output();
    check(output.find("PYTHON_RUN_OK") != std::string::npos,
          "运行当前 Python 文件得到真实解释器输出");
    check(output.find("中文输出") != std::string::npos,
          "Python 中文输出在 Windows 管道中保持 UTF-8");
    check(read_file(root / "python-relative-result.txt") == "ok" &&
              !fs::exists(fs::current_path() / "python-relative-result.txt"),
          "Python 相对路径以当前源码目录而不是编辑器启动目录解析");
  }
  {
#ifdef _WIN32
    const fs::path venv_python = root / ".venv" / "Scripts" / "python.exe";
#else
    const fs::path venv_python = root / ".venv" / "bin" / "python";
#endif
    write_file(venv_python, "selection placeholder\n");
    RecordingProcessHost process;
    ui::Workspace workspace(ui::Theme{});
    workspace.set_process_host(&process);
    workspace.open_folder(root.string());
    workspace.open_path(source.string());
    ui::KeyEvent run;
    run.ctrl = true;
    run.key = ui::Key::F5;
    workspace.key(run);
    check(process.commands.size() == 1 && process.commands.front().find(".venv") != std::string::npos,
          "Python 单文件运行自动选择项目 .venv 解释器");
  }
  {
    const fs::path project = root / "python-interpreter";
    write_file(project / "main.py", "print('configured')\n");
#ifdef _WIN32
    write_file(project / ".venv" / "Scripts" / "python.exe", "selection placeholder\n");
#else
    write_file(project / ".venv" / "bin" / "python", "selection placeholder\n");
#endif
    write_file(project / "custom" / "python.exe", "selection placeholder\n");
    write_file(project / ".vscode" / "settings.json",
               R"({"python.defaultInterpreterPath":"${workspaceFolder}/custom/python.exe"})");
    RecordingProcessHost process;
    ui::Workspace workspace(ui::Theme{});
    workspace.set_process_host(&process);
    workspace.open_folder(project.string());
    workspace.open_path((project / "main.py").string());
    ui::KeyEvent run;
    run.ctrl = true;
    run.key = ui::Key::F5;
    workspace.key(run);
    check(process.commands.size() == 1 &&
              process.commands.front().find("custom") != std::string::npos &&
              process.commands.front().find(".venv") == std::string::npos,
          "python.defaultInterpreterPath 优先于自动发现的 .venv");
  }
  {
    const fs::path project = root / "real-venv";
    write_file(project / "main.py",
               "import sys\nprint(sys.executable)\nprint(sys.prefix)\nprint('REAL_VENV_OK')\n");
    const std::string create = core::shell::in_dir(
        core::from_path(project),
        std::string(core::shell::kPython) + " -m venv --without-pip .venv");
    const platform::ExecResult created = platform::exec(create);
    if (created.code != 0) {
      std::printf("SKIP 无法创建 --without-pip 真实 venv，跳过真实 venv 运行回归\n");
      return;
    }
    platform::ProcessHost process;
    ui::Workspace workspace(ui::Theme{});
    workspace.set_process_host(&process);
    workspace.open_folder(project.string());
    workspace.open_path((project / "main.py").string());
    ui::KeyEvent run;
    run.ctrl = true;
    run.key = ui::Key::F5;
    workspace.key(run);
    std::string output;
    for (int i = 0; i < 1000 && process.running(); ++i) {
      output += process.take_output();
      process.poll();
      std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    process.poll();
    output += process.take_output();
    if (output.find("REAL_VENV_OK") == std::string::npos ||
        output.find(".venv") == std::string::npos)
      std::fprintf(stderr, "     真实 venv 输出=[%s]\n", output.c_str());
    check(output.find("REAL_VENV_OK") != std::string::npos &&
              output.find(".venv") != std::string::npos,
          "QUANTA 自动发现并执行真实隔离 .venv 中的 Python");
  }
}

void test_python_debugpy_integration(const fs::path& root) {
  const std::string interpreter = test_python_command();
  if (interpreter.empty()) {
    std::printf("SKIP 未设置 QUANTA_TEST_PYTHON，不运行可选 debugpy 集成测试\n");
    return;
  }
  const fs::path project = root / "python-debugpy";
  const fs::path source = project / "main.py";
  write_file(source, "value = 1\nvalue += 1\nprint(value)\n");
  core::Json settings = core::Json::object();
  settings.set("python.defaultInterpreterPath", core::Json(interpreter));
  write_file(project / ".vscode" / "settings.json", settings.dump());
  write_file(project / ".vscode" / "launch.json", R"({
    "configurations":[{"type":"debugpy","program":"${workspaceFolder}/main.py"}]
  })");
  core::DapClient dap;
  dap.attach(std::make_unique<platform::Subprocess>());
  ui::Workspace workspace(ui::Theme{});
  workspace.set_dap_client(&dap);
  bool stopped = false;
  bool continued = false;
  bool terminated = false;
  bool have_vars = false;
  bool have_eval = false;
  bool eval_requested = false;
  std::string eval_value;
  std::string output;
  dap.on_ready = [&] { workspace.debug_on_ready(); };
  dap.on_stopped = [&](const std::string&, int, const std::string& reason) {
    stopped = true;
    workspace.debug_on_stopped(reason);
  };
  dap.on_stack = [&](const std::vector<core::DapFrame>& frames) { workspace.debug_on_stack(frames); };
  dap.on_variables = [&](const std::vector<core::DapVar>& vars) {
    bool has_value = false;
    for (const auto& var : vars)
      if (var.name == "value") has_value = true;
    have_vars = has_value;
    workspace.debug_on_variables(vars);
  };
  dap.on_evaluate = [&](const std::string& value) {
    eval_value = value;
    have_eval = true;
  };
  dap.on_continued = [&] { workspace.debug_on_continued(); };
  dap.on_terminated = [&] {
    terminated = true;
    workspace.debug_on_terminated();
  };
  dap.on_output = [&](const std::string& text) { output += text; };
  dap.on_log = [&](const std::string& text) {
    output += "[log] " + text + "\n";
    workspace.debug_log(text);
  };
  workspace.open_folder(project.string());
  workspace.open_path(source.string());
  workspace.toggle_breakpoint_at(2);
  ui::KeyEvent start;
  start.key = ui::Key::F5;
  workspace.key(start);
  for (int i = 0; i < 2000 && !terminated; ++i) {
    dap.pump();
    if (stopped && !continued) {
      if (!have_vars) {
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
        continue;
      }
      if (!eval_requested) {
        eval_requested = true;
        dap.evaluate("value + 10");
      }
      if (!have_eval) {
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
        continue;
      }
      continued = true;
      workspace.debug_start_or_continue();
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
  }
  if (!(stopped && continued && terminated && output.find("2") != std::string::npos)) {
    std::fprintf(stderr, "     debugpy stopped=%d continued=%d terminated=%d output=[%s]\n",
                 stopped, continued, terminated, output.c_str());
    PositionPainter painter;
    workspace.draw(painter);
    for (const auto& entry : painter.entries)
      if (entry.text.find("python") != std::string::npos || entry.text.find("失败") != std::string::npos ||
          entry.text.find("启动") != std::string::npos || entry.text.find("路径") != std::string::npos)
        std::fprintf(stderr, "     面板=[%s]\n", entry.text.c_str());
  }
  check(have_vars, "真实 debugpy：停止时能看到局部变量 value");
  check(have_eval && eval_value.find("11") != std::string::npos,
        "真实 debugpy：求值 value + 10 得到 11");
  check(stopped && continued && terminated && output.find("2") != std::string::npos,
        "真实 debugpy 命中 Python 断点、继续并输出后正常退出");
  dap.stop();
}

void test_python_debugpy_exception_breakpoint(const fs::path& root) {
  const std::string interpreter = test_python_command();
  if (interpreter.empty()) {
    std::printf("SKIP 未设置 QUANTA_TEST_PYTHON，跳过 debugpy 异常断点回归\n");
    return;
  }
  const fs::path project = root / "python-debugpy-exception";
  const fs::path source = project / "main.py";
  write_file(source,
             "def run():\n"
             "    try:\n"
             "        raise ValueError('boom')\n"
             "    except ValueError:\n"
             "        print('CAUGHT_AFTER_CONTINUE')\n"
             "\n"
             "run()\n");
  core::Json settings = core::Json::object();
  settings.set("python.defaultInterpreterPath", core::Json(interpreter));
  write_file(project / ".vscode" / "settings.json", settings.dump());
  write_file(project / ".vscode" / "launch.json", R"({
    "configurations":[{"type":"debugpy","program":"${workspaceFolder}/main.py"}]
  })");
  core::DapClient dap;
  dap.attach(std::make_unique<platform::Subprocess>());
  ui::Workspace workspace(ui::Theme{});
  workspace.set_dap_client(&dap);
  bool stopped = false;
  bool have_stack = false;
  bool continued = false;
  bool terminated = false;
  std::string stop_reason;
  std::string stop_path;
  int stop_line = 0;
  std::string output;
  dap.on_ready = [&] { workspace.debug_on_ready(); };
  dap.on_stopped = [&](const std::string&, int, const std::string& reason) {
    stopped = true;
    stop_reason = reason;
    workspace.debug_on_stopped(reason);
  };
  dap.on_stack = [&](const std::vector<core::DapFrame>& frames) {
    if (!frames.empty()) {
      have_stack = true;
      stop_path = frames.front().path;
      stop_line = frames.front().line;
    }
    workspace.debug_on_stack(frames);
  };
  dap.on_variables = [&](const std::vector<core::DapVar>& vars) {
    workspace.debug_on_variables(vars);
  };
  dap.on_evaluate = [&](const std::string& value) { workspace.debug_show_value(value); };
  dap.on_continued = [&] { workspace.debug_on_continued(); };
  dap.on_terminated = [&] {
    terminated = true;
    workspace.debug_on_terminated();
  };
  dap.on_output = [&](const std::string& text) {
    output += text;
    workspace.debug_output(text);
  };
  dap.on_log = [&](const std::string& text) {
    output += "[log] " + text + "\n";
    workspace.debug_log(text);
  };
  workspace.open_folder(project.string());
  workspace.open_path(source.string());
  // debugpy 的已捕获异常映射为 raised；F5 前打开勾选，ready 时按声明发送。
  workspace.toggle_exception_breakpoints(1);
  ui::KeyEvent start;
  start.key = ui::Key::F5;
  workspace.key(start);
  for (int i = 0; i < 2000 && !terminated; ++i) {
    workspace.poll_process();
    dap.pump();
    if (stopped && have_stack && !continued) {
      continued = true;
      workspace.debug_start_or_continue();
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
  }
  if (!(stopped && continued && terminated &&
        output.find("CAUGHT_AFTER_CONTINUE") != std::string::npos)) {
    std::fprintf(stderr,
                 "     debugpy exception stopped=%d have_stack=%d continued=%d terminated=%d "
                 "reason=[%s] output=[%s]\n",
                 stopped ? 1 : 0, have_stack ? 1 : 0, continued ? 1 : 0, terminated ? 1 : 0,
                 stop_reason.c_str(), output.c_str());
  }
  check(stopped && (stop_reason.find("exception") != std::string::npos ||
                    stop_reason.find("raise") != std::string::npos) &&
            stop_path.find("main.py") != std::string::npos && stop_line == 3,
        "真实 debugpy：已捕获异常断点在 raise 处停住");
  check(continued && terminated && output.find("CAUGHT_AFTER_CONTINUE") != std::string::npos &&
            !workspace.debugging(),
        "真实 debugpy：异常断点继续后执行 except 分支并正常退出");
  dap.stop();
}

void test_python_lsp_uses_project_environment(const fs::path& root) {
  const fs::path project = root / "python-lsp-venv";
  const fs::path source = project / "package" / "module.py";
  write_file(source, "value = 1\n");
#ifdef _WIN32
  write_file(project / ".venv" / "bin" / "python.exe", "selection placeholder\n");
#else
  write_file(project / ".venv" / "bin" / "python", "selection placeholder\n");
#endif
  auto transport = std::make_unique<ScriptedTransport>();
  ScriptedTransport* scripted = transport.get();
  core::LspClient python;
  python.attach(std::move(transport));
  ui::Workspace workspace(ui::Theme{});
  workspace.set_lsp_servers(nullptr, &python);
  workspace.open_folder(project.string());
  workspace.open_path(source.string());
  workspace.lsp_tick();
  std::error_code ec;
  check(scripted->starts == 1 && scripted->command.find(".venv") != std::string::npos &&
            scripted->command.find("-m pylsp") != std::string::npos &&
            fs::equivalent(core::to_path(scripted->cwd), project, ec) && !ec,
        "Python LSP 使用项目 venv 并以工作区根而不是嵌套文件目录启动");
}

void test_call_hierarchy_flow(const fs::path& root) {
  const fs::path project = root / "call-hierarchy";
  const fs::path source = project / "main.cpp";
  write_file(source, "int compute() { return 1; }\nint main() { return compute(); }\n");
  auto transport = std::make_unique<ScriptedTransport>();
  ScriptedTransport* scripted = transport.get();
  core::LspClient cpp;
  cpp.attach(std::move(transport));
  ui::Workspace workspace(ui::Theme{});
  workspace.set_metrics(8, 16, 20, 15);
  workspace.resize(1280, 860);
  workspace.set_lsp_servers(&cpp, nullptr);
  workspace.open_folder(project.string());
  workspace.open_path(source.string());
  workspace.lsp_tick();  // 启动服务器（initialize）
  workspace.lsp_tick();  // didOpen
  const auto frame = [scripted](std::string_view body) {
    scripted->incoming += "Content-Length: " + std::to_string(body.size()) + "\r\n\r\n" +
                          std::string(body);
  };
  ui::KeyEvent show;
  show.shift = true;
  show.alt = true;
  show.code = 'h';
  workspace.key(show);
  check(scripted->outgoing.find("prepareCallHierarchy") != std::string::npos,
        "Shift+Alt+H 向语言服务器查询光标处符号");
  frame(R"json({"jsonrpc":"2.0","id":2,"result":[{"name":"compute","kind":12,"uri":"file:///tmp/ws/a.cpp","range":{"start":{"line":0,"character":0},"end":{"line":0,"character":4}}}]})json");
  cpp.pump();
  PositionPainter direction_painter;
  workspace.draw(direction_painter);
  bool saw_title = false;
  for (const auto& entry : direction_painter.entries)
    if (entry.text.find("调用层级") != std::string::npos) saw_title = true;
  check(saw_title, "调用层级先让用户选择查询方向");
  ui::KeyEvent enter;
  enter.key = ui::Key::Enter;
  workspace.key(enter);
  check(scripted->outgoing.find("callHierarchy/incomingCalls") != std::string::npos,
        "选择方向后查询调用者");
  frame(R"json({"jsonrpc":"2.0","id":3,"result":[{"from":{"name":"main","kind":12,"uri":"file:///tmp/ws/b.cpp","range":{"start":{"line":1,"character":0},"end":{"line":4,"character":1}}},"fromRanges":[{"start":{"line":1,"character":20},"end":{"line":1,"character":29}}]}]})json");
  cpp.pump();
  PositionPainter caller_painter;
  workspace.draw(caller_painter);
  bool saw_caller = false;
  for (const auto& entry : caller_painter.entries)
    if (entry.text.find("main") != std::string::npos) saw_caller = true;
  check(saw_caller, "调用者列表展示符号名与位置");
}

void test_type_hierarchy_flow(const fs::path& root) {
  const fs::path project = root / "type-hierarchy";
  const fs::path source = project / "main.cpp";
  write_file(source, "struct Base {};\nstruct Derived : Base {};\n");
  auto transport = std::make_unique<ScriptedTransport>();
  ScriptedTransport* scripted = transport.get();
  core::LspClient cpp;
  cpp.attach(std::move(transport));
  ui::Workspace workspace(ui::Theme{});
  workspace.set_metrics(8, 16, 20, 15);
  workspace.resize(1280, 860);
  workspace.set_lsp_servers(&cpp, nullptr);
  workspace.open_folder(project.string());
  workspace.open_path(source.string());
  workspace.lsp_tick();
  workspace.lsp_tick();
  const auto frame = [scripted](std::string_view body) {
    scripted->incoming += "Content-Length: " + std::to_string(body.size()) + "\r\n\r\n" +
                          std::string(body);
  };
  ui::KeyEvent show;
  show.shift = true;
  show.alt = true;
  show.code = 't';
  workspace.key(show);
  check(scripted->outgoing.find("prepareTypeHierarchy") != std::string::npos,
        "Shift+Alt+T 向语言服务器查询类型层级");
  frame(R"json({"jsonrpc":"2.0","id":2,"result":[{"name":"Derived","kind":5,"uri":"file:///tmp/ws/a.cpp","range":{"start":{"line":1,"character":0},"end":{"line":1,"character":6}}}]})json");
  cpp.pump();
  PositionPainter direction_painter;
  workspace.draw(direction_painter);
  bool saw_title = false;
  for (const auto& entry : direction_painter.entries)
    if (entry.text.find("类型层级") != std::string::npos) saw_title = true;
  check(saw_title, "类型层级先让用户选择父类型或子类型");
  ui::KeyEvent enter;
  enter.key = ui::Key::Enter;
  workspace.key(enter);
  check(scripted->outgoing.find("typeHierarchy/supertypes") != std::string::npos,
        "选择方向后查询父类型");
  frame(R"json({"jsonrpc":"2.0","id":3,"result":[{"name":"Base","kind":5,"uri":"file:///tmp/ws/b.cpp","range":{"start":{"line":0,"character":0},"end":{"line":0,"character":6}}}]})json");
  cpp.pump();
  PositionPainter super_painter;
  workspace.draw(super_painter);
  bool saw_base = false;
  for (const auto& entry : super_painter.entries)
    if (entry.text.find("Base") != std::string::npos) saw_base = true;
  check(saw_base, "父类型列表展示类型名与位置");
}

void test_workspace_conditional_logpoint(const fs::path& root) {
#ifdef __APPLE__
  if (!std::getenv("QUANTA_TEST_CXX_DAP")) {
    std::printf("SKIP macOS 非交互会话跳过条件断点/日志点实机测试\n");
    return;
  }
#else
  if (!gdb_available()) { std::printf("SKIP 未安装 gdb，跳过条件断点回归\n"); return; }
#endif
  const fs::path source = root / "conditional-log.cpp";
  write_file(source, "int main() {\n  int value = 42;\n  value++;\n  return value - 43;\n}\n");
  struct Result {
    bool stopped = false;
    bool terminated = false;
    std::string output;
  };
  const auto run = [&](bool logpoint) {
    Result result;
    platform::ProcessHost process;
    core::DapClient dap;
    dap.attach(std::make_unique<platform::Subprocess>());
    ui::Workspace workspace(ui::Theme{});
    workspace.set_process_host(&process);
    workspace.set_dap_client(&dap);
    dap.on_ready = [&] { workspace.debug_on_ready(); };
    dap.on_stopped = [&](const std::string&, int, const std::string& reason) {
      result.stopped = true;
      workspace.debug_on_stopped(reason);
    };
    dap.on_stack = [&](const std::vector<core::DapFrame>& frames) {
      workspace.debug_on_stack(frames);
    };
    dap.on_variables = [&](const std::vector<core::DapVar>& vars) {
      workspace.debug_on_variables(vars);
    };
    dap.on_continued = [&] { workspace.debug_on_continued(); };
    dap.on_terminated = [&] {
      result.terminated = true;
      workspace.debug_on_terminated();
    };
    dap.on_output = [&](const std::string& text) {
      result.output += text;
      workspace.debug_output(text);
    };
    dap.on_log = [&](const std::string& text) {
      result.output += text;
      workspace.debug_log(text);
    };
    workspace.open_path(source.string());
    if (logpoint) {
      workspace.set_logpoint();
      workspace.text("HIT {value}");
    } else {
      workspace.set_condition_breakpoint();
      workspace.text("value == 99");
    }
    ui::KeyEvent enter;
    enter.key = ui::Key::Enter;
    workspace.key(enter);
    ui::KeyEvent start;
    start.key = ui::Key::F5;
    workspace.key(start);
    bool continued = false;
    for (int i = 0; i < 2000 && !result.terminated; ++i) {
      workspace.poll_process();
      dap.pump();
      if (result.stopped && !continued) {
        continued = true;
        workspace.debug_start_or_continue();
      }
      std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    dap.stop();
    return result;
  };
  const Result conditional = run(false);
  check(!conditional.stopped && conditional.terminated,
        "条件不满足时断点不会暂停程序");
  const Result log = run(true);
  check(log.output.find("HIT") != std::string::npos, "日志点输出表达式值");
  check(!log.stopped && log.terminated, "日志点不会暂停程序");
}

void test_workspace_step_in_out(const fs::path& root) {
#ifdef __APPLE__
  if (!std::getenv("QUANTA_TEST_CXX_DAP")) {
    std::printf("SKIP macOS 非交互会话跳过步入/步出实机测试\n");
    return;
  }
#else
  if (!gdb_available()) { std::printf("SKIP 未安装 gdb，跳过单步回归\n"); return; }
#endif
  const fs::path source = root / "step-in-out.cpp";
  write_file(source,
             "int increment(int value) {\n"
             "  return value + 1;\n"
             "}\n"
             "int main() {\n"
             "  int value = 42;\n"
             "  value = increment(value);\n"
             "  return value - 43;\n"
             "}\n");
  platform::ProcessHost process;
  core::DapClient dap;
  dap.attach(std::make_unique<platform::Subprocess>());
  ui::Workspace workspace(ui::Theme{});
  workspace.set_process_host(&process);
  workspace.set_dap_client(&dap);
  bool terminated = false;
  int stack_line = 0;
  dap.on_ready = [&] { workspace.debug_on_ready(); };
  dap.on_stopped = [&](const std::string&, int, const std::string& reason) {
    workspace.debug_on_stopped(reason);
  };
  dap.on_stack = [&](const std::vector<core::DapFrame>& frames) {
    if (!frames.empty()) stack_line = frames.front().line;
    workspace.debug_on_stack(frames);
  };
  dap.on_variables = [&](const std::vector<core::DapVar>& vars) {
    workspace.debug_on_variables(vars);
  };
  dap.on_continued = [&] { workspace.debug_on_continued(); };
  dap.on_terminated = [&] {
    terminated = true;
    workspace.debug_on_terminated();
  };
  dap.on_output = [&](const std::string& text) { workspace.debug_output(text); };
  dap.on_log = [&](const std::string& text) { workspace.debug_log(text); };
  workspace.open_path(source.string());
  workspace.toggle_breakpoint_at(6);
  ui::KeyEvent start;
  start.key = ui::Key::F5;
  workspace.key(start);
  bool entered = false;
  bool returned = false;
  bool continued = false;
  for (int i = 0; i < 2000 && !terminated; ++i) {
    workspace.poll_process();
    dap.pump();
    if (stack_line == 6 && !entered) {
      entered = true;
      workspace.debug_step_in();
    } else if (stack_line == 2 && !returned) {
      returned = true;
      workspace.debug_step_out();
    } else if (returned && stack_line >= 6 && !continued) {
      continued = true;
      workspace.debug_start_or_continue();
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
  }
  check(entered && returned, "F11 进入函数且 Shift+F11 跳出函数");
  check(stack_line >= 6 && continued && terminated, "跳出后继续执行并正常退出");
  check(!workspace.debugging(), "单步进出后调试状态正确复位");
  dap.stop();
}

void test_workspace_watch_and_frames(const fs::path& root) {
#ifdef __APPLE__
  if (!std::getenv("QUANTA_TEST_CXX_DAP")) {
    std::printf("SKIP macOS 非交互会话跳过监视与栈帧实机测试\n");
    return;
  }
#else
  if (!gdb_available()) { std::printf("SKIP 未安装 gdb，跳过监视/调用栈回归\n"); return; }
#endif
  const fs::path source = root / "watch-frames.cpp";
  const std::string source_text =
      "int inner() {\n"
      "  int value = 1;\n"
      "  int result = value + 1;\n"
      "  return result;\n"
      "}\n"
      "int main() {\n"
      "  int value = 42;\n"
      "  value = inner();\n"
      "  return value - 2;\n"
      "}\n";
  write_file(source, source_text);
  platform::ProcessHost process;
  core::DapClient dap;
  dap.attach(std::make_unique<platform::Subprocess>());
  ui::Workspace workspace(ui::Theme{});
  workspace.set_process_host(&process);
  workspace.set_dap_client(&dap);
  bool terminated = false;
  bool switched = false;
  bool inner_watch_ok = false;
  bool outer_watch_ok = false;
  bool outer_vars_ok = false;
  bool outer_editor_ok = false;
  std::string inner_watch;
  std::string outer_watch;
  std::vector<core::DapFrame> frames;
  dap.on_ready = [&] { workspace.debug_on_ready(); };
  dap.on_stopped = [&](const std::string&, int, const std::string& reason) {
    workspace.debug_on_stopped(reason);
  };
  dap.on_stack = [&](const std::vector<core::DapFrame>& next) {
    frames = next;
    workspace.debug_on_stack(next);
  };
  dap.on_variables = [&](const std::vector<core::DapVar>& vars) {
    workspace.debug_on_variables(vars);
  };
  dap.on_evaluate = [&](const std::string& value) {
    workspace.debug_show_value(value);
  };
  dap.on_continued = [&] { workspace.debug_on_continued(); };
  dap.on_terminated = [&] {
    terminated = true;
    workspace.debug_on_terminated();
  };
  dap.on_output = [&](const std::string& text) { workspace.debug_output(text); };
  dap.on_log = [&](const std::string& text) { workspace.debug_log(text); };
  workspace.open_path(source.string());
  workspace.toggle_breakpoint_at(3);
  workspace.add_watch();
  workspace.text("value");
  ui::KeyEvent enter;
  enter.key = ui::Key::Enter;
  workspace.key(enter);
  ui::KeyEvent start;
  start.key = ui::Key::F5;
  workspace.key(start);
  bool continued = false;
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(20);
  for (int i = 0; i < 2000 && !terminated && std::chrono::steady_clock::now() < deadline;
       ++i) {
    workspace.poll_process();
    dap.pump();
    // 先等栈顶 inner 帧的监视真正回填再切父帧，否则会拿到切帧后的值造成假阳性。
    if (!switched && frames.size() > 1 && !workspace.debug_watch_value("value").empty()) {
      const std::string value = workspace.debug_watch_value("value");
      if (value.find("42") == std::string::npos) {
        inner_watch = value;
        inner_watch_ok = value.find('1') != std::string::npos;
        switched = true;
        workspace.debug_goto_frame(1);
      }
    }
    if (switched && !outer_watch_ok) {
      const std::string value = workspace.debug_watch_value("value");
      if (value.find("42") != std::string::npos) {
        outer_watch = value;
        outer_watch_ok = true;
      }
    }
    if (outer_watch_ok && !outer_vars_ok) {
      for (const core::DapVar& var : workspace.debug_variables())
        if (var.name == "value" && var.value.find("42") != std::string::npos)
          outer_vars_ok = true;
    }
    if (outer_watch_ok && outer_vars_ok && !outer_editor_ok && frames.size() > 1) {
      size_t line_begin = 0;
      for (int line = 1; line < frames[1].line; ++line) {
        const size_t nl = source_text.find('\n', line_begin);
        if (nl == std::string::npos) break;
        line_begin = nl + 1;
      }
      outer_editor_ok = workspace.title().find("watch-frames.cpp") != std::string::npos &&
                        workspace.caret_offset() == line_begin;
    }
    if (outer_watch_ok && outer_vars_ok && outer_editor_ok && !continued) {
      continued = true;
      workspace.debug_start_or_continue();
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
  }
  check(inner_watch_ok, "真实 gdb：栈顶 inner 帧监视 value 返回内层值 1");
  check(outer_watch_ok, "真实 gdb：切到父帧后监视 value 返回父帧值 42");
  check(switched && frames.size() > 1 && frames[1].name == "main",
        "调试面板可切换到父调用栈帧 main");
  check(outer_vars_ok, "真实 gdb：切到父帧后变量 value 显示 42");
  check(outer_editor_ok, "真实 gdb：切到父帧后编辑器跳到父帧源码行");
  if (!(inner_watch_ok && outer_watch_ok && outer_vars_ok && outer_editor_ok && continued &&
        terminated)) {
    std::fprintf(stderr,
                 "     watch inner=[%s] outer=[%s] switched=%d frames=%zu outer_vars=%d "
                 "outer_editor=%d continued=%d terminated=%d\n",
                 inner_watch.c_str(), outer_watch.c_str(), switched ? 1 : 0, frames.size(),
                 outer_vars_ok ? 1 : 0, outer_editor_ok ? 1 : 0, continued ? 1 : 0,
                 terminated ? 1 : 0);
  }
  check(continued && terminated && !workspace.debugging(),
        "监视与栈帧切换后继续执行并正常退出");
  dap.stop();
}

void test_lsp_request_timeout(const fs::path& root) {
  const fs::path source = root / "lsp-timeout.cpp";
  write_file(source, "int main() {}\n");
  ScriptedTransport transport;
  core::LspClient client;
  client.attach(&transport);
  ui::Workspace workspace(ui::Theme{});
  workspace.set_lsp_servers(&client, nullptr);
  workspace.open_path(source.string());
  workspace.lsp_tick();
  const std::string initialize = "{\"jsonrpc\":\"2.0\",\"id\":1,\"result\":{}}";
  transport.incoming += "Content-Length: " + std::to_string(initialize.size()) +
                        "\r\n\r\n" + initialize;
  client.pump();
  workspace.lsp_tick();
  ui::KeyEvent complete;
  complete.ctrl = true;
  complete.code = ' ';
  workspace.key(complete);
  std::this_thread::sleep_for(std::chrono::milliseconds(10100));
  workspace.lsp_tick();
  const std::string stale =
      "{\"jsonrpc\":\"2.0\",\"id\":2,\"result\":[{\"label\":\"STALE_COMPLETION\"}]}";
  transport.incoming += "Content-Length: " + std::to_string(stale.size()) + "\r\n\r\n" + stale;
  client.pump();
  ui::KeyEvent accept;
  accept.key = ui::Key::Enter;
  workspace.key(accept);
  save(workspace);
  check(read_file(source).find("STALE_COMPLETION") == std::string::npos,
        "LSP 请求超时后迟到补全不会落入当前文档");
}

void test_lsp_completion_request_identity(const fs::path& root) {
  const fs::path source = root / "lsp-request-id.cpp";
  write_file(source, "int main() {}\n");
  ScriptedTransport transport;
  core::LspClient client;
  client.attach(&transport);
  ui::Workspace workspace(ui::Theme{});
  workspace.set_lsp_servers(&client, nullptr);
  workspace.open_path(source.string());
  workspace.lsp_tick();
  const std::string initialize = "{\"jsonrpc\":\"2.0\",\"id\":1,\"result\":{}}";
  transport.incoming += "Content-Length: " + std::to_string(initialize.size()) +
                        "\r\n\r\n" + initialize;
  client.pump();
  workspace.lsp_tick();
  ui::KeyEvent complete;
  complete.ctrl = true;
  complete.code = ' ';
  const auto request = [&] { workspace.key(complete); };
  const auto result = [&](int id, const char* label) {
    const std::string body = "{\"jsonrpc\":\"2.0\",\"id\":" + std::to_string(id) +
                             ",\"result\":[{\"label\":\"" + label + "\"}]}";
    transport.incoming += "Content-Length: " + std::to_string(body.size()) + "\r\n\r\n" + body;
    client.pump();
  };
  request();  // id=2，随后取消。
  ui::KeyEvent escape;
  escape.key = ui::Key::Escape;
  workspace.key(escape);
  request();  // id=3，这次仍在等待。
  result(2, "STALE_COMPLETION");
  ToastPainter stale;
  workspace.draw(stale);
  check(std::none_of(stale.texts.begin(), stale.texts.end(), [](const std::string& text) {
          return text.find("STALE_COMPLETION") != std::string::npos;
        }),
        "旧补全响应不会落入下一次请求");

  const std::string error =
      "{\"jsonrpc\":\"2.0\",\"id\":3,\"error\":{\"code\":-1,\"message\":\"failed\"}}";
  transport.incoming += "Content-Length: " + std::to_string(error.size()) + "\r\n\r\n" + error;
  client.pump();  // 错误没有 result，也应结束 id=3 的等待。
  request();      // id=4，验证错误之后可以立即重试。
  result(4, "FRESH_COMPLETION");
  ui::KeyEvent accept;
  accept.key = ui::Key::Enter;
  workspace.key(accept);
  save(workspace);
  const std::string saved = read_file(source);
  check(saved.find("FRESH_COMPLETION") != std::string::npos &&
            saved.find("STALE_COMPLETION") == std::string::npos,
        "错误响应结束等待且最新补全可正常接受");
}

void test_lsp_navigation_request_identity(const fs::path& root) {
  const fs::path source = root / "lsp-navigation-id.cpp";
  write_file(source, "int value = 0;\n");
  {
    ScriptedTransport transport;
    core::LspClient client;
    client.attach(&transport);
    ui::Workspace workspace(ui::Theme{});
    workspace.set_lsp_servers(&client, nullptr);
    workspace.open_path(source.string());
    workspace.lsp_tick();
    const std::string init = "{\"jsonrpc\":\"2.0\",\"id\":1,\"result\":{}}";
    transport.incoming += "Content-Length: " + std::to_string(init.size()) + "\r\n\r\n" + init;
    client.pump();
    workspace.lsp_tick();
    const auto rename = [&](const char* name) {
      ui::KeyEvent right;
      right.key = ui::Key::Right;
      for (int i = 0; i < 3; ++i) workspace.key(right);
      ui::KeyEvent f2;
      f2.key = ui::Key::F2;
      workspace.key(f2);
      workspace.text(name);
      ui::KeyEvent enter;
      enter.key = ui::Key::Enter;
      workspace.key(enter);
    };
    const auto edit = [&](int id, const char* replacement) {
      const std::string body =
          "{\"jsonrpc\":\"2.0\",\"id\":" + std::to_string(id) +
          ",\"result\":{\"changes\":{\"" + core::path_to_uri(source.string()) +
          "\":[{\"range\":{\"start\":{\"line\":0,\"character\":0},"
          "\"end\":{\"line\":0,\"character\":3}},\"newText\":\"" + replacement +
          "\"}]}}}";
      transport.incoming += "Content-Length: " + std::to_string(body.size()) + "\r\n\r\n" + body;
      client.pump();
    };
    rename("first");
    rename("second");
    edit(2, "STALE");
    save(workspace);
    check(read_file(source) == "int value = 0;\n", "旧重命名响应不会修改文档");
    edit(3, "fresh");
    save(workspace);
    check(read_file(source) == "fresh value = 0;\n", "最新重命名响应正常应用");
  }

  {
    write_file(source, "int value = 0;\n");
    ScriptedTransport transport;
    core::LspClient client;
    client.attach(&transport);
    ui::Workspace workspace(ui::Theme{});
    workspace.set_lsp_servers(&client, nullptr);
    workspace.open_path(source.string());
    workspace.lsp_tick();
    const std::string init = "{\"jsonrpc\":\"2.0\",\"id\":1,\"result\":{}}";
    transport.incoming += "Content-Length: " + std::to_string(init.size()) + "\r\n\r\n" + init;
    client.pump();
    workspace.lsp_tick();
    ui::KeyEvent actions;
    actions.ctrl = true;
    actions.code = '.';
    workspace.key(actions);  // id=2
    workspace.key(actions);  // id=3
    const std::string old_actions =
        "{\"jsonrpc\":\"2.0\",\"id\":2,\"result\":[{\"title\":\"STALE_ACTION\"}]}";
    transport.incoming += "Content-Length: " + std::to_string(old_actions.size()) +
                          "\r\n\r\n" + old_actions;
    client.pump();
    ToastPainter action_view;
    workspace.draw(action_view);
    check(std::none_of(action_view.texts.begin(), action_view.texts.end(),
                       [](const std::string& text) {
                         return text.find("STALE_ACTION") != std::string::npos;
                       }),
          "旧代码操作响应不会覆盖新选择器");
    const std::string latest_actions = "{\"jsonrpc\":\"2.0\",\"id\":3,\"result\":[]}";
    transport.incoming += "Content-Length: " + std::to_string(latest_actions.size()) +
                          "\r\n\r\n" + latest_actions;
    client.pump();

    const auto symbols = [&] {
      ui::KeyEvent show;
      show.ctrl = true;
      show.code = 't';
      workspace.key(show);
      workspace.text("value");
      ui::KeyEvent enter;
      enter.key = ui::Key::Enter;
      workspace.key(enter);
    };
    symbols();  // id=4
    symbols();  // id=5
    const std::string old_symbols =
        "{\"jsonrpc\":\"2.0\",\"id\":4,\"result\":[{\"name\":\"STALE_SYMBOL\","
        "\"kind\":12,\"location\":{\"uri\":\"" + core::path_to_uri(source.string()) +
        "\",\"range\":{\"start\":{\"line\":0,\"character\":0},"
        "\"end\":{\"line\":0,\"character\":3}}}}]}";
    transport.incoming += "Content-Length: " + std::to_string(old_symbols.size()) +
                          "\r\n\r\n" + old_symbols;
    client.pump();
    ToastPainter symbol_view;
    workspace.draw(symbol_view);
    check(std::none_of(symbol_view.texts.begin(), symbol_view.texts.end(),
                       [](const std::string& text) {
                         return text.find("STALE_SYMBOL") != std::string::npos;
                       }),
          "旧工作区符号响应不会覆盖新选择器");
    const std::string latest_symbols = "{\"jsonrpc\":\"2.0\",\"id\":5,\"result\":[]}";
    transport.incoming += "Content-Length: " + std::to_string(latest_symbols.size()) +
                          "\r\n\r\n" + latest_symbols;
    client.pump();
  }
}

void test_lsp_disconnect_discards_pending(const fs::path& root) {
  const fs::path source = root / "lsp-stale.cpp";
  const std::string original = "int main() {}\n";
  write_file(source, original);
  ScriptedTransport transport;
  core::LspClient client;
  client.attach(&transport);
  ui::Workspace workspace(ui::Theme{});
  workspace.set_lsp_servers(&client, nullptr);
  workspace.open_path(source.string());
  workspace.lsp_tick();
  const std::string initialize = "{\"jsonrpc\":\"2.0\",\"id\":1,\"result\":{}}";
  transport.incoming += "Content-Length: " + std::to_string(initialize.size()) +
                        "\r\n\r\n" + initialize;
  client.pump();
  workspace.lsp_tick();
  ui::KeyEvent complete;
  complete.ctrl = true;
  complete.code = ' ';
  workspace.key(complete);
  transport.alive_ = false;
  workspace.lsp_tick();
  const std::string stale =
      "{\"jsonrpc\":\"2.0\",\"id\":2,\"result\":[{\"label\":\"STALE_COMPLETION\"}]}";
  transport.incoming += "Content-Length: " + std::to_string(stale.size()) + "\r\n\r\n" + stale;
  client.pump();
  ui::KeyEvent accept;
  accept.key = ui::Key::Enter;
  workspace.key(accept);
  save(workspace);
  check(read_file(source).find("STALE_COMPLETION") == std::string::npos,
        "LSP 断开后旧补全响应不会落入当前文档");
}

void test_lsp_restart_resync() {
  ScriptedTransport transport;
  core::LspClient client;
  client.attach(&transport);
  const auto initialize = [&transport] {
    const std::string body = "{\"jsonrpc\":\"2.0\",\"id\":1,\"result\":{}}";
    transport.incoming += "Content-Length: " + std::to_string(body.size()) + "\r\n\r\n" + body;
  };
  const auto open_document = [&] {
    client.did_open("restart.cpp", "int main() {}\n");
    initialize();
    client.pump();
    return transport.outgoing.find("textDocument/didOpen") != std::string::npos &&
           transport.outgoing.find("\"version\":1") != std::string::npos;
  };
  check(client.start("mock", ".") && open_document(), "LSP 首次初始化后同步文档");
  client.stop();
  transport.outgoing.clear();
  check(client.start("mock", ".") && open_document() && transport.starts == 2,
        "LSP 重启后重新 didOpen 且版本从一重新开始");
}

void test_lsp_start_failure_backoff(const fs::path& root) {
  const fs::path cpp_file = root / "lsp-backoff.cpp";
  const fs::path py_file = root / "lsp-backoff.py";
  write_file(cpp_file, "int main() {}\n");
  write_file(py_file, "print('ok')\n");
  core::LspClient cpp;
  core::LspClient python;
  FailingTransport cpp_transport;
  FailingTransport python_transport;
  cpp.attach(&cpp_transport);
  python.attach(&python_transport);
  ui::Workspace workspace(ui::Theme{});
  workspace.set_lsp_servers(&cpp, &python);
  workspace.open_path(cpp_file.string());
  for (int i = 0; i < 50; ++i) workspace.lsp_tick();
  check(cpp_transport.starts == 1, "clangd 启动失败后不会连续重复拉起");
  workspace.open_or_focus(py_file.string());
  for (int i = 0; i < 50; ++i) workspace.lsp_tick();
  check(python_transport.starts == 1, "pylsp 使用独立的启动失败退避状态");
  check(cpp_transport.starts == 1, "切换语言不会清除已有退避状态");
}

void test_lsp_python_start_preflight(const fs::path& root) {
  const fs::path project = root / "lsp-py-preflight";
  const fs::path source = project / "main.py";
  write_file(source, "value = 1\n");
  // 该组专测显式 pylsp 后端的预检与回退顺序。
  write_file(project / ".quanta" / "settings.json", R"({"python_lsp":"pylsp"})");
#ifdef _WIN32
  write_file(project / ".venv" / "Scripts" / "python.exe", "placeholder\n");
#else
  write_file(project / ".venv" / "bin" / "python", "placeholder\n");
#endif
  {
    auto transport = std::make_unique<ScriptedTransport>();
    ScriptedTransport* scripted = transport.get();
    core::LspClient python;
    python.attach(std::move(transport));
    ui::Workspace workspace(ui::Theme{});
    workspace.set_metrics(8, 16, 20, 15);
    workspace.resize(1280, 860);
    std::vector<std::string> probes;
    workspace.tool_checker = [&](const std::string& cmd) {
      probes.push_back(cmd);
      return cmd.find(".venv") != std::string::npos &&
             cmd.find("-m pylsp") != std::string::npos;
    };
    workspace.set_lsp_servers(nullptr, &python);
    workspace.open_folder(project.string());
    workspace.open_path(source.string());
    workspace.lsp_tick();
    check(scripted->starts == 1 && scripted->command.find(".venv") != std::string::npos &&
              scripted->command.find("-m pylsp") != std::string::npos,
          "Python LSP：项目解释器有 pylsp 时用项目解释器 -m pylsp");
    check(!probes.empty() && probes.front().find(".venv") != std::string::npos &&
              probes.front().find("-m pylsp") != std::string::npos,
          "Python LSP：预检命令带项目解释器与 -m pylsp");
    const std::string toasts = wide_toast_text(workspace);
    check(toasts.find("回退") == std::string::npos &&
              toasts.find("语言服务器不可用") == std::string::npos,
          "Python LSP：项目解释器可用时不误报回退或缺工具");
  }
  {
    auto transport = std::make_unique<ScriptedTransport>();
    ScriptedTransport* scripted = transport.get();
    core::LspClient python;
    python.attach(std::move(transport));
    ui::Workspace workspace(ui::Theme{});
    workspace.set_metrics(8, 16, 20, 15);
    workspace.resize(1280, 860);
    std::vector<std::string> probes;
    workspace.tool_checker = [&](const std::string& cmd) {
      probes.push_back(cmd);
      return cmd == "pylsp";
    };
    workspace.set_lsp_servers(nullptr, &python);
    workspace.open_folder(project.string());
    workspace.open_path(source.string());
    workspace.lsp_tick();
    check(scripted->starts == 1 && scripted->command == "pylsp",
          "Python LSP：项目解释器缺 pylsp 但 PATH 有 pylsp 时回退系统 pylsp");
    const std::string toasts = wide_toast_text(workspace);
    check(toasts.find("项目解释器未安装 pylsp，已回退系统 pylsp") != std::string::npos &&
              toasts.find("pip install python-lsp-server") != std::string::npos,
          "Python LSP：回退系统 pylsp 时提示安装建议");
    workspace.lsp_tick();
    const std::string again = wide_toast_text(workspace);
    const size_t first = again.find("回退系统 pylsp");
    check(first != std::string::npos &&
              again.find("回退系统 pylsp", first + 1) == std::string::npos,
          "Python LSP：回退提示只通知一次");
  }
  {
    auto transport = std::make_unique<ScriptedTransport>();
    ScriptedTransport* scripted = transport.get();
    core::LspClient python;
    python.attach(std::move(transport));
    ui::Workspace workspace(ui::Theme{});
    workspace.set_metrics(8, 16, 20, 15);
    workspace.resize(1280, 860);
    std::vector<std::string> probes;
    workspace.tool_checker = [&](const std::string& cmd) {
      probes.push_back(cmd);
      return false;
    };
    workspace.set_lsp_servers(nullptr, &python);
    workspace.open_folder(project.string());
    workspace.open_path(source.string());
    workspace.lsp_tick();
    check(scripted->starts == 0 && !python.running(),
          "Python LSP：项目解释器与 PATH 都没有 pylsp 时不启动进程");
    check(probes.size() >= 2 && probes[0].find(".venv") != std::string::npos &&
              probes[0].find("-m pylsp") != std::string::npos && probes[1] == "pylsp",
          "Python LSP：依次预检项目解释器 -m pylsp 与 PATH pylsp");
    const std::string toasts = wide_toast_text(workspace);
    check(toasts.find("Python 语言服务器不可用") != std::string::npos &&
              toasts.find(".venv") != std::string::npos &&
              toasts.find("-m pip install python-lsp-server") != std::string::npos &&
              toasts.find("python.defaultInterpreterPath") != std::string::npos,
          "Python LSP：缺 pylsp 提示解释器路径、安装命令与 settings 配置项");
    workspace.lsp_tick();
    const std::string again = wide_toast_text(workspace);
    const size_t first = again.find("Python 语言服务器不可用");
    check(first != std::string::npos &&
              again.find("Python 语言服务器不可用", first + 1) == std::string::npos,
          "Python LSP：缺 pylsp 提示只通知一次并进入 30s 退避");
  }
}

void test_lsp_clangd_preflight_and_quick_exit(const fs::path& root) {
  const fs::path missing_project = root / "lsp-cpp-missing";
  const fs::path missing_source = missing_project / "main.cpp";
  write_file(missing_source, "int main() {}\n");
  {
    auto transport = std::make_unique<ScriptedTransport>();
    ScriptedTransport* scripted = transport.get();
    core::LspClient cpp;
    cpp.attach(std::move(transport));
    ui::Workspace workspace(ui::Theme{});
    workspace.set_metrics(8, 16, 20, 15);
    workspace.resize(1280, 860);
    std::vector<std::string> probes;
    workspace.tool_checker = [&](const std::string& cmd) {
      probes.push_back(cmd);
      return false;
    };
    workspace.set_lsp_servers(&cpp, nullptr);
    workspace.open_folder(missing_project.string());
    workspace.open_path(missing_source.string());
    workspace.lsp_tick();
    check(scripted->starts == 0 && probes.size() == 1 && probes.front() == "clangd",
          "C++ LSP：预检 clangd 缺失时不启动进程");
    const std::string toasts = wide_toast_text(workspace);
    check(toasts.find("未找到 clangd") != std::string::npos &&
              toasts.find("apt install clangd") != std::string::npos &&
              toasts.find("编辑功能不受影响") != std::string::npos,
          "C++ LSP：缺 clangd 给出明确安装建议且说明编辑不受影响");
    workspace.lsp_tick();
    const std::string again = wide_toast_text(workspace);
    const size_t first = again.find("未找到 clangd");
    check(probes.size() == 1 && first != std::string::npos &&
              again.find("未找到 clangd", first + 1) == std::string::npos,
          "C++ LSP：缺 clangd 只通知一次并进入 30s 退避");
  }
  const fs::path exited_project = root / "lsp-cpp-exit";
  const fs::path exited_source = exited_project / "main.cpp";
  write_file(exited_source, "int main() {}\n");
  {
    auto transport = std::make_unique<ScriptedTransport>();
    ScriptedTransport* scripted = transport.get();
    core::LspClient cpp;
    cpp.attach(std::move(transport));
    ui::Workspace workspace(ui::Theme{});
    workspace.set_metrics(8, 16, 20, 15);
    workspace.resize(1280, 860);
    workspace.tool_checker = [](const std::string&) { return true; };
    workspace.set_lsp_servers(&cpp, nullptr);
    workspace.open_folder(exited_project.string());
    workspace.open_path(exited_source.string());
    workspace.lsp_tick();
    check(scripted->starts == 1, "C++ LSP：clangd 预检通过后正常启动");
    scripted->alive_ = false;  // 模拟子进程启动后立即退出
    workspace.lsp_tick();
    const std::string toasts = wide_toast_text(workspace);
    check(toasts.find("语言服务器启动后立即退出") != std::string::npos &&
              toasts.find("clangd") != std::string::npos,
          "LSP 启动后立即退出时通知命令与排查原因");
    workspace.lsp_tick();
    const std::string again = wide_toast_text(workspace);
    const size_t first = again.find("语言服务器启动后立即退出");
    check(scripted->starts == 1 && first != std::string::npos &&
              again.find("语言服务器启动后立即退出", first + 1) == std::string::npos,
          "LSP 快速退出提示只通知一次且退避期内不重复拉起");
    ui::KeyEvent commands;
    commands.ctrl = true;
    commands.shift = true;
    commands.code = 'p';
    workspace.key(commands);
    workspace.text("重新启动语言服务器");
    ui::KeyEvent enter;
    enter.key = ui::Key::Enter;
    workspace.key(enter);
    check(scripted->starts == 2, "手动重启语言服务器重置快速退出与退避状态");
  }
}

void test_dap_start_preflight_diagnostics(const fs::path& root) {
  const fs::path py_project = root / "dap-py-preflight";
  const fs::path py_source = py_project / "main.py";
  write_file(py_source, "value = 1\n");
#ifdef _WIN32
  write_file(py_project / ".venv" / "Scripts" / "python.exe", "placeholder\n");
#else
  write_file(py_project / ".venv" / "bin" / "python", "placeholder\n");
#endif
  {
    auto transport = std::make_unique<ScriptedTransport>();
    ScriptedTransport* scripted = transport.get();
    core::DapClient dap;
    dap.attach(std::move(transport));
    ui::Workspace workspace(ui::Theme{});
    workspace.set_metrics(8, 16, 20, 15);
    workspace.resize(1280, 860);
    workspace.set_dap_client(&dap);
    std::vector<std::string> probes;
    workspace.tool_checker = [&](const std::string& cmd) {
      probes.push_back(cmd);
      return false;
    };
    workspace.open_folder(py_project.string());
    workspace.open_path(py_source.string());
    ui::KeyEvent start;
    start.key = ui::Key::F5;
    workspace.key(start);
    check(scripted->starts == 0 && !dap.running() && !workspace.debugging(),
          "Python DAP：项目解释器缺 debugpy 时不启动适配器也不改跑系统解释器");
    check(!probes.empty() && probes.front().find(".venv") != std::string::npos &&
              probes.front().find("-m debugpy") != std::string::npos,
          "Python DAP：启动前用项目解释器预检 -m debugpy");
    PositionPainter panel_view;
    workspace.draw(panel_view);
    const std::string toasts = wide_toast_text(workspace);
    check(painter_has_text(panel_view, "未安装 debugpy") &&
              painter_has_text(panel_view, "-m pip install debugpy") &&
              painter_has_text(panel_view, "python.defaultInterpreterPath") &&
              painter_has_text(panel_view, ".venv") &&
              toasts.find("未安装 debugpy") != std::string::npos,
          "Python DAP：面板给出解释器路径、安装 debugpy 命令与 settings 配置提示");
  }
  {
    auto transport = std::make_unique<ScriptedTransport>();
    ScriptedTransport* scripted = transport.get();
    core::DapClient dap;
    dap.attach(std::move(transport));
    ui::Workspace workspace(ui::Theme{});
    workspace.set_metrics(8, 16, 20, 15);
    workspace.resize(1280, 860);
    workspace.set_dap_client(&dap);
    workspace.tool_checker = [](const std::string& cmd) {
      return cmd.find(".venv") != std::string::npos &&
             cmd.find("-m debugpy") != std::string::npos;
    };
    workspace.open_folder(py_project.string());
    workspace.open_path(py_source.string());
    ui::KeyEvent start;
    start.key = ui::Key::F5;
    workspace.key(start);
    check(scripted->starts == 1 && dap.running() && workspace.debugging() &&
              scripted->outgoing.find("initialize") != std::string::npos,
          "Python DAP：项目解释器有 debugpy 时正常启动适配器");
    PositionPainter panel_view;
    workspace.draw(panel_view);
    check(painter_has_text(panel_view, ".venv") &&
              painter_has_text(panel_view, "-m debugpy.adapter"),
          "Python DAP：正常启动时面板保留实际适配器命令");
    dap.stop();
  }
  const fs::path cpp_project = root / "dap-cpp-preflight";
  const fs::path cpp_source = cpp_project / "main.cpp";
  const fs::path cpp_target = cpp_project / "app";
  write_file(cpp_source, "int main() { return 0; }\n");
  write_file(cpp_target, "prebuilt-target\n");
  write_file(cpp_project / ".vscode" / "launch.json", R"({
    "configurations": [{"type": "cppdbg", "program": "${workspaceFolder}/app"}]
  })");
  {
    auto transport = std::make_unique<ScriptedTransport>();
    ScriptedTransport* scripted = transport.get();
    core::DapClient dap;
    dap.attach(std::move(transport));
    ui::Workspace workspace(ui::Theme{});
    workspace.set_metrics(8, 16, 20, 15);
    workspace.resize(1280, 860);
    workspace.set_dap_client(&dap);
    std::vector<std::string> probes;
    workspace.tool_checker = [&](const std::string& cmd) {
      probes.push_back(cmd);
      return false;
    };
    workspace.open_folder(cpp_project.string());
    workspace.open_path(cpp_source.string());
    ui::KeyEvent start;
    start.key = ui::Key::F5;
    workspace.key(start);
    check(scripted->starts == 0 && !workspace.debugging() && probes.size() == 1 &&
              probes.front() == "gdb",
          "C++ DAP：默认 gdb 路径预检缺失时不启动适配器");
    PositionPainter panel_view;
    workspace.draw(panel_view);
    check(painter_has_text(panel_view, "未找到 gdb") &&
              painter_has_text(panel_view, "apt install gdb"),
          "C++ DAP：gdb 缺失给出明确安装提示");
  }
  {
    auto transport = std::make_unique<ScriptedTransport>();
    ScriptedTransport* scripted = transport.get();
    core::DapClient dap;
    dap.attach(std::move(transport));
    ui::Workspace workspace(ui::Theme{});
    workspace.set_metrics(8, 16, 20, 15);
    workspace.resize(1280, 860);
    workspace.set_dap_client(&dap);
    workspace.set_cpp_debugger("custom-dap --stdio", false);
    std::vector<std::string> probes;
    workspace.tool_checker = [&](const std::string& cmd) {
      probes.push_back(cmd);
      return false;
    };
    workspace.open_folder(cpp_project.string());
    workspace.open_path(cpp_source.string());
    ui::KeyEvent start;
    start.key = ui::Key::F5;
    workspace.key(start);
    check(probes.empty() && scripted->starts == 1 && workspace.debugging() &&
              scripted->command == "custom-dap --stdio",
          "C++ DAP：自定义适配器命令不探测 gdb 并照常启动");
    dap.stop();
  }
}

void test_debug_adapter_exit_command_notice(const fs::path& root) {
  const fs::path project = root / "dap-exit-command";
  const fs::path source = project / "main.py";
  write_file(source, "value = 1\n");
#ifdef _WIN32
  write_file(project / ".venv" / "Scripts" / "python.exe", "placeholder\n");
#else
  write_file(project / ".venv" / "bin" / "python", "placeholder\n");
#endif
  auto transport = std::make_unique<ScriptedTransport>();
  ScriptedTransport* scripted = transport.get();
  core::DapClient dap;
  dap.attach(std::move(transport));
  ui::Workspace workspace(ui::Theme{});
  workspace.set_metrics(8, 16, 20, 15);
  workspace.resize(1280, 860);
  workspace.set_dap_client(&dap);
  workspace.tool_checker = [](const std::string& cmd) {
    return cmd.find("-m debugpy") != std::string::npos;
  };
  int disconnects = 0;
  dap.on_disconnect = [&] {
    ++disconnects;
    workspace.debug_on_adapter_exit();
  };
  dap.on_terminated = [&] { workspace.debug_on_terminated(); };
  workspace.open_folder(project.string());
  workspace.open_path(source.string());
  ui::KeyEvent start;
  start.key = ui::Key::F5;
  workspace.key(start);
  check(workspace.debugging() && scripted->starts == 1,
        "适配器快速退出前置：适配器已启动");
  scripted->alive_ = false;
  dap.pump();
  check(disconnects == 1 && !workspace.debugging(), "适配器快速退出被检测并复位调试状态");
  const std::string toasts = wide_toast_text(workspace);
  PositionPainter panel_view;
  workspace.draw(panel_view);
  check(toasts.find("调试适配器意外退出") != std::string::npos &&
            toasts.find(".venv") != std::string::npos &&
            toasts.find("-m debugpy.adapter") != std::string::npos,
        "适配器意外退出提示带上本次适配器命令");
  check(painter_has_text(panel_view, "-m debugpy.adapter") &&
            painter_has_text(panel_view, "不是正常结束") &&
            !painter_has_text(panel_view, "[调试会话结束]"),
        "适配器退出面板区分意外退出与正常 terminated");
}

void test_real_clangd_symbols_and_call_hierarchy(const fs::path& root,
                                                      const std::string& project_name) {
  if (!tool_available("clangd")) {
    std::printf("SKIP 未安装 clangd，跳过真实 clangd 集成回归\n");
    return;
  }
  const fs::path project = root / project_name;
  const fs::path source = project / "main.cpp";
  const std::string code =
      "int add(int a, int b) { return a + b; }\n"
      "int main() { int value = add(1, 2); return value; }\n";
  std::error_code project_ec;
  fs::create_directories(core::io_path(core::from_path(project)), project_ec);
  check(!project_ec && core::write_all(core::from_path(source), code), "真实 clangd 用例源码写入");
  if (project_ec) return;
  const std::string call_line = code.substr(code.find('\n') + 1);
  const size_t call_at = call_line.find("add(");
  if (call_at == std::string::npos) {
    check(false, "真实 clangd 用例源码里找不到调用点");
    return;
  }

  core::LspClient client;
  client.attach(std::make_unique<platform::Subprocess>());
  bool have_definition = false;
  core::LspLocation definition;
  std::string hover;
  bool have_completion = false;
  std::vector<core::LspCompletion> completions;
  std::string signature;
  bool have_signature = false;
  std::vector<core::LspLocation> references;
  bool have_references = false;
  bool have_items = false;
  std::vector<core::LspCallItem> items;
  bool have_incoming = false;
  std::vector<core::LspCall> incoming;
  bool have_rename = false;
  core::Json rename_edit;
  bool have_symbols = false;
  std::vector<core::LspSymbol> symbols;
  client.on_symbols = [&](int, std::vector<core::LspSymbol> items) {
    symbols = std::move(items);
    have_symbols = true;
  };
  bool have_doc_symbols = false;
  std::vector<core::LspDocumentSymbol> doc_symbols;
  client.on_document_symbols = [&](int, std::vector<core::LspDocumentSymbol> items) {
    doc_symbols = std::move(items);
    have_doc_symbols = true;
  };
  bool have_folds = false;
  std::vector<core::LspFoldingRange> folds;
  client.on_folding_ranges = [&](int, std::vector<core::LspFoldingRange> items) {
    folds = std::move(items);
    have_folds = true;
  };
  client.on_definition = [&](int, std::vector<core::LspLocation> locations) {
    if (!locations.empty()) {
      definition = locations.front();
      have_definition = true;
    }
  };
  client.on_hover = [&](int, std::string text) { hover = std::move(text); };
  client.on_completion = [&](int, std::vector<core::LspCompletion> items) {
    completions = std::move(items);
    have_completion = true;
  };
  client.on_signature = [&](int, std::string text) {
    signature = std::move(text);
    have_signature = true;
  };
  client.on_references = [&](int, std::vector<core::LspLocation> locations) {
    references = std::move(locations);
    have_references = true;
  };
  client.on_call_hierarchy = [&](int, std::vector<core::LspCallItem> value) {
    items = std::move(value);
    have_items = true;
  };
  client.on_incoming_calls = [&](int, std::vector<core::LspCall> value) {
    incoming = std::move(value);
    have_incoming = true;
  };
  client.on_rename = [&](int, core::Json edit) {
    rename_edit = std::move(edit);
    have_rename = true;
  };
  // 长路径工程：clangd 的 cwd 也走短路径影子，否则 CreateProcess 起不来。
  std::string launch_cwd = core::from_path(project);
  const std::string project_alias = platform::ascii_alias_dir(launch_cwd);
  if (!project_alias.empty()) launch_cwd = project_alias;
  if (!client.start("clangd --background-index=false --log=error", launch_cwd,
                    core::from_path(project))) {
    check(false, "真实 clangd 启动失败");
    return;
  }
  const std::string path = core::from_path(fs::absolute(source));
  client.did_open(path, code);
  const core::LspPosition call_pos{1, static_cast<int>(call_at)};
  // clangd 的 AST 是异步构建的：刚 didOpen 就请求可能拿到空结果，重试几次再判定。
  for (int attempt = 0; attempt < 8 && !have_definition; ++attempt) {
    client.definition(path, call_pos);
    for (int i = 0; i < 60 && !have_definition; ++i) {
      client.pump();
      std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    if (!have_definition) std::this_thread::sleep_for(std::chrono::milliseconds(200));
  }
  check(have_definition && fs::path(definition.path).filename() == "main.cpp" &&
            definition.range.start.line == 0,
        "真实 clangd：跳转到 add 的定义");

  // 悬停与引用：等 AST 就绪后应该稳定返回。
  client.hover(path, core::LspPosition{0, 5});
  for (int i = 0; i < 200 && hover.empty(); ++i) {
    client.pump();
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
  }
  check(hover.find("add") != std::string::npos, "真实 clangd：悬停显示 add 的签名");
  client.references(path, core::LspPosition{0, 5});
  for (int i = 0; i < 300 && !have_references; ++i) {
    client.pump();
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
  }
  check(have_references && references.size() >= 2, "真实 clangd：引用同时包含定义与调用点");

  const size_t value_at = call_line.rfind("value");
  if (value_at != std::string::npos) {
    client.completion(path, core::LspPosition{1, static_cast<int>(value_at + 2)});
    for (int i = 0; i < 300 && !have_completion; ++i) {
      client.pump();
      std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    bool has_value = false;
    for (const auto& item : completions)
      if (item.label == "value" && item.insert_text == "value") has_value = true;
    check(have_completion && has_value,
          "真实 clangd：补全列表包含 value，且插入文本已去掉前导空格");
  }
  client.signature_help(path, core::LspPosition{1, static_cast<int>(call_at + 4)});
  for (int i = 0; i < 300 && !have_signature; ++i) {
    client.pump();
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
  }
  check(have_signature && signature.find("add") != std::string::npos,
        "真实 clangd：签名帮助返回 add 的参数");

  client.rename(path, core::LspPosition{0, 4}, "add2");
  for (int i = 0; i < 300 && !have_rename; ++i) {
    client.pump();
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
  }
  const std::string rename_text = rename_edit.is_null() ? std::string() : rename_edit.dump();
  check(have_rename && rename_text.find("add2") != std::string::npos,
        "真实 clangd：重命名返回包含新名字的 WorkspaceEdit");

  client.workspace_symbols("add");
  for (int i = 0; i < 300 && !have_symbols; ++i) {
    client.pump();
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
  }
  bool symbol_add = false;
  for (const auto& symbol : symbols)
    if (symbol.name == "add") symbol_add = true;
  check(have_symbols && symbol_add, "真实 clangd：工作区符号包含 add");
  client.document_symbols(path);
  for (int i = 0; i < 300 && !have_doc_symbols; ++i) {
    client.pump();
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
  }
  bool doc_add = false;
  bool doc_main = false;
  for (const auto& symbol : doc_symbols) {
    if (symbol.name == "add" && symbol.row == 0) doc_add = true;
    if (symbol.name == "main") doc_main = true;
  }
  check(have_doc_symbols && doc_add && doc_main,
        "真实 clangd：文档符号包含 add/main");

  client.prepare_call_hierarchy(path, call_pos);
  for (int i = 0; i < 500 && !have_items; ++i) {
    client.pump();
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
  }
  check(have_items && !items.empty() && items.front().name == "add",
        "真实 clangd：prepareCallHierarchy 认出 add");
  if (!items.empty()) {
    client.incoming_calls(items.front());
    for (int i = 0; i < 500 && !have_incoming; ++i) {
      client.pump();
      std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    bool main_calls_it = false;
    for (const core::LspCall& call : incoming)
      if (call.item.name == "main") main_calls_it = true;
    check(have_incoming && main_calls_it, "真实 clangd：incomingCalls 里能看到 main 调用 add");
  }
  const fs::path fold_source = project / "fold.cpp";
  const std::string fold_code = "int f() {\n  int a = 1;\n  int b = 2;\n  return a + b;\n}\n";
  if (core::write_all(core::from_path(fold_source), fold_code)) {
    client.did_open(core::from_path(fold_source), fold_code);
    client.folding_ranges(core::from_path(fold_source));
    for (int i = 0; i < 300 && !have_folds; ++i) {
      client.pump();
      std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    bool fold_function = false;
    for (const auto& range : folds)
      if (range.start_line == 0 && range.end_line >= 3) fold_function = true;
    check(have_folds && fold_function, "真实 clangd：foldingRange 覆盖多行函数");
  }
  client.stop();
  platform::remove_tree(core::from_path(project));
}

void test_real_clang_format(const fs::path& root) {
  if (!tool_available("clang-format")) {
    std::printf("SKIP 未安装 clang-format，跳过真实格式化回归\n");
    return;
  }
  const fs::path project = root / "real-format";
  const fs::path source = project / "messy.cpp";
  write_file(source, "int  main(){int x=1;return x;}\n");
  ui::Workspace workspace(ui::Theme{});
  workspace.set_metrics(8, 16, 20, 15);
  workspace.resize(1280, 860);
  workspace.open_path(source.string());
  workspace.set_formatter([](const std::string& path, const std::string& text, int first,
                             int last) -> std::string {
    std::string tool = "clang-format -i ";
    if (first > 0 && last >= first)
      tool = "clang-format -i --lines=" + std::to_string(first) + ":" + std::to_string(last) + " ";
    std::error_code ec;
    static int sequence = 0;
    const fs::path tmp =
        fs::temp_directory_path(ec) /
        ("quanta-fmt-test-" + std::to_string(++sequence) + "-" +
         std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()) + ".cpp");
    if (ec || !core::write_all(core::from_path(tmp), text)) return {};
    const platform::ExecResult result =
        platform::exec(tool + core::shell::quote(core::from_path(tmp)));
    std::string formatted;
    if (result.code == 0) formatted = core::read_all(core::from_path(tmp));
    fs::remove(tmp, ec);
    (void)path;
    return formatted;
  });
  ui::KeyEvent format;
  format.ctrl = true;
  format.shift = true;
  format.code = 'i';
  workspace.key(format);
  save(workspace);
  const std::string formatted = read_file(source);
  check(formatted.find("int main()") != std::string::npos &&
            formatted.find("int x = 1") != std::string::npos,
        "真实 clang-format：格式化文档结果写回编辑器并保存");
}

void test_lsp_manual_restart(const fs::path& root) {
  const fs::path source = root / "lsp-restart.cpp";
  write_file(source, "int main() {}\n");
  core::LspClient client;
  FailingTransport failing;
  client.attach(&failing);
  ui::Workspace workspace(ui::Theme{});
  workspace.resize(1280, 860);
  workspace.set_lsp_servers(&client, nullptr);
  workspace.open_path(source.string());
  workspace.lsp_tick();
  ToastPainter before;
  workspace.draw(before);
  check(std::any_of(before.texts.begin(), before.texts.end(), [](const std::string& text) {
          return text.find("clangd 未运行") != std::string::npos;
        }),
        "语言服务不可用后状态栏持续显示");

  ScriptedTransport available;
  client.attach(&available);
  ui::KeyEvent commands;
  commands.ctrl = true;
  commands.shift = true;
  commands.code = 'p';
  workspace.key(commands);
  workspace.text("重新启动语言服务器");
  ui::KeyEvent enter;
  enter.key = ui::Key::Enter;
  workspace.key(enter);
  check(available.starts == 1 &&
            available.outgoing.find("\"method\":\"initialize\"") != std::string::npos,
        "手动重启立即恢复语言服务初始化");
  ToastPainter after;
  workspace.draw(after);
  check(std::none_of(after.texts.begin(), after.texts.end(), [](const std::string& text) {
          return text.find("clangd 未运行") != std::string::npos;
        }),
        "语言服务恢复后清除未运行状态");
}

void test_formatter_failure_guidance(const fs::path& root) {
  const struct {
    const char* filename;
    const char* tool;
  } cases[] = {{"format-fail.cpp", "clang-format"}, {"format-fail.py", "black"}};
  for (const auto& item : cases) {
    const fs::path source = root / item.filename;
    write_file(source, "int  main() {}\n");
    ui::Workspace workspace(ui::Theme{});
    workspace.resize(1280, 860);
    workspace.set_formatter(
        [](const std::string&, const std::string&, int, int) { return std::string(); });
    workspace.open_path(source.string());
    ui::KeyEvent format;
    format.alt = true;
    format.shift = true;
    format.code = 'f';
    workspace.key(format);
    ToastPainter painter;
    workspace.draw(painter);
    check(std::any_of(painter.texts.begin(), painter.texts.end(), [&](const std::string& text) {
            return text.find(item.tool) != std::string::npos &&
                   text.find("安装") != std::string::npos;
          }) && read_file(source) == "int  main() {}\n",
          item.tool == std::string("black") ? "black 失败提示安装且不改文档"
                                           : "clang-format 失败提示安装且不改文档");
  }
}

void test_format_shorter_document_cursor(const fs::path& root) {
  const fs::path source = root / "format-shorter.cpp";
  std::string original;
  for (int i = 0; i < 100; ++i)
    original += "int value" + std::to_string(i) + " = " + std::to_string(i) + ";\n";
  write_file(source, original);
  ui::Workspace workspace(ui::Theme{});
  workspace.resize(1280, 860);
  workspace.set_formatter([](const std::string&, const std::string&, int, int) {
    return std::string("int main() {}\n");
  });
  workspace.open_path(source.string());
  ui::KeyEvent end;
  end.ctrl = true;
  end.key = ui::Key::End;
  workspace.key(end);
  ui::KeyEvent format;
  format.alt = true;
  format.shift = true;
  format.code = 'f';
  workspace.key(format);
  int x = 0, y = 0, h = 0;
  check(workspace.ime_caret_rect(x, y, h) && x >= 0 && y >= 0,
        "格式化缩短文档后 IME 光标定位仍有效");
  workspace.text("// after format\n");
  save(workspace);
  const std::string edited = read_file(source);
  check(edited.find("// after format\n") != std::string::npos &&
            edited.find("int main() {}\n") != std::string::npos &&
            edited.size() == std::string("// after format\nint main() {}\n").size(),
        "格式化缩短文档后可继续输入并保存");
  ui::KeyEvent undo;
  undo.ctrl = true;
  undo.code = 'z';
  workspace.key(undo);
  workspace.key(undo);
  save(workspace);
  check(read_file(source) == original, "继续输入和格式化均可逐级撤销");

  ui::Workspace history(ui::Theme{});
  history.resize(1280, 860);
  MemoryClipboard clipboard;
  history.set_clipboard(&clipboard);
  history.set_formatter([](const std::string&, const std::string&, int, int) {
    return std::string("int main() {}\n");
  });
  history.open_path(source.string());
  ui::KeyEvent all;
  all.ctrl = true;
  all.code = 'a';
  history.key(all);
  history.key(format);
  history.key(undo);
  ui::KeyEvent copy;
  copy.ctrl = true;
  copy.code = 'c';
  history.key(copy);
  check(clipboard.value == original && !history.dirty(),
        "格式化撤销恢复原始全选和已保存状态");
  ui::KeyEvent redo;
  redo.ctrl = true;
  redo.code = 'y';
  history.key(redo);
  save(history);
  check(read_file(source) == "int main() {}\n", "格式化视图恢复后重做结果仍可保存");
}

void test_workspace_edit_syncs_cursor(const fs::path& root) {
  const fs::path source = root / "workspace-edit.cpp";
  std::string original;
  for (int i = 0; i < 100; ++i) original += "int old_name" + std::to_string(i) + " = 0;\n";
  write_file(source, original);
  ScriptedTransport transport;
  core::LspClient client;
  client.attach(&transport);
  ui::Workspace workspace(ui::Theme{});
  workspace.resize(1280, 860);
  workspace.set_lsp_servers(&client, nullptr);
  workspace.open_path(source.string());
  workspace.lsp_tick();
  const std::string initialize = "{\"jsonrpc\":\"2.0\",\"id\":1,\"result\":{}}";
  transport.incoming += "Content-Length: " + std::to_string(initialize.size()) +
                        "\r\n\r\n" + initialize;
  client.pump();
  workspace.lsp_tick();

  ui::KeyEvent right;
  right.key = ui::Key::Right;
  for (int i = 0; i < 3; ++i) workspace.key(right);  // 落在首个 int 标识符末尾。
  ui::KeyEvent rename;
  rename.key = ui::Key::F2;
  workspace.key(rename);
  workspace.text("new_name");
  ui::KeyEvent enter;
  enter.key = ui::Key::Enter;
  workspace.key(enter);
  ui::KeyEvent end;
  end.ctrl = true;
  end.key = ui::Key::End;
  workspace.key(end);  // 请求尚未返回时移到旧文档末尾，模拟真实异步响应。
  const std::string uri = core::path_to_uri(source.string());
  const std::string result =
      "{\"jsonrpc\":\"2.0\",\"id\":2,\"result\":{\"changes\":{\"" + uri +
      "\":[{\"range\":{\"start\":{\"line\":0,\"character\":0},"
      "\"end\":{\"line\":100,\"character\":0}},\"newText\":\"int main() {}\\n\"}]}}}";
  transport.incoming += "Content-Length: " + std::to_string(result.size()) + "\r\n\r\n" + result;
  client.pump();
  int x = 0, y = 0, h = 0;
  check(workspace.ime_caret_rect(x, y, h) && x >= 0 && y >= 0,
        "WorkspaceEdit 缩短文档后光标定位有效");
  save(workspace);
  const std::string saved = read_file(source);
  if (saved != "int main() {}\n")
    std::fprintf(stderr, "LSP 重命名诊断：请求=%s\n保存正文=%s\n", transport.outgoing.c_str(),
                 saved.c_str());
  check(saved == "int main() {}\n", "LSP 重命名结果可正确保存");
  ui::KeyEvent undo;
  undo.ctrl = true;
  undo.code = 'z';
  workspace.key(undo);
  PositionPainter status;
  workspace.draw(status);
  check(std::any_of(status.texts.begin(), status.texts.end(), [](const std::string& text) {
          return text == "Ln 101, Col 1";
        }),
        "WorkspaceEdit 撤销恢复原文末尾光标");
  ui::KeyEvent redo;
  redo.ctrl = true;
  redo.code = 'y';
  workspace.key(redo);
  save(workspace);
  check(read_file(source) == "int main() {}\n" && !workspace.dirty(),
        "WorkspaceEdit 重做恢复结果和已保存状态");
}

void test_document_changes_and_apply_edit(const fs::path& root) {
  for (bool server_request : {false, true}) {
    const fs::path source = root / (server_request ? "server-apply.cpp" : "document-changes.cpp");
    write_file(source, "int value = 0;\n");
    ScriptedTransport transport;
    core::LspClient client;
    client.attach(&transport);
    ui::Workspace workspace(ui::Theme{});
    workspace.set_lsp_servers(&client, nullptr);
    workspace.open_path(source.string());
    workspace.lsp_tick();
    const std::string initialize = "{\"jsonrpc\":\"2.0\",\"id\":1,\"result\":{}}";
    transport.incoming += "Content-Length: " + std::to_string(initialize.size()) +
                          "\r\n\r\n" + initialize;
    client.pump();
    workspace.lsp_tick();
    if (!server_request) {
      ui::KeyEvent right;
      right.key = ui::Key::Right;
      for (int i = 0; i < 3; ++i) workspace.key(right);
      ui::KeyEvent rename;
      rename.key = ui::Key::F2;
      workspace.key(rename);
      workspace.text("renamed");
      ui::KeyEvent enter;
      enter.key = ui::Key::Enter;
      workspace.key(enter);
    }
    const std::string uri = core::path_to_uri(source.string());
    const std::string edit =
        "{\"documentChanges\":[{\"textDocument\":{\"uri\":\"" + uri +
        "\"},\"edits\":[{\"range\":{\"start\":{\"line\":0,\"character\":4},"
        "\"end\":{\"line\":0,\"character\":9}},\"newText\":\"renamed\"}]}]}";
    const std::string body =
        server_request
            ? "{\"jsonrpc\":\"2.0\",\"id\":77,\"method\":\"workspace/applyEdit\","
              "\"params\":{\"edit\":" + edit + "}}"
            : "{\"jsonrpc\":\"2.0\",\"id\":2,\"result\":" + edit + "}";
    transport.incoming += "Content-Length: " + std::to_string(body.size()) + "\r\n\r\n" + body;
    client.pump();
    save(workspace);
    check(read_file(source) == "int renamed = 0;\n",
          server_request ? "服务器主动 applyEdit 应用 documentChanges"
                         : "重命名响应应用 documentChanges");
    if (server_request)
      check(transport.outgoing.find("\"id\":77") != std::string::npos &&
                transport.outgoing.find("\"applied\":true") != std::string::npos,
            "workspace/applyEdit 成功后回复 applied=true");
  }
}

void test_apply_edit_failure_and_partial(const fs::path& root) {
  for (bool opened_target : {false, true}) {
    const fs::path project =
        root / (opened_target ? "partial-apply-opened" : "partial-apply-unopened");
    const fs::path target = project / "partial-target.cpp";
    const fs::path missing = project / "partial-missing.cpp";
    write_file(target, "int value = 0;\n");
    ScriptedTransport transport;
    core::LspClient client;
    client.attach(&transport);
    ui::Workspace workspace(ui::Theme{});
    workspace.set_metrics(8, 16, 20, 15);
    workspace.resize(1280, 860);
    workspace.set_lsp_servers(&client, nullptr);
    client.start("mock", project.string());
    if (opened_target) workspace.open_path(target.string());
    const auto edit_for = [](const fs::path& path, const char* replacement) {
      return "\"" + core::path_to_uri(core::from_path(fs::absolute(path))) +
             "\":[{\"range\":{\"start\":{\"line\":0,\"character\":0},"
             "\"end\":{\"line\":0,\"character\":3}},\"newText\":\"" + replacement +
             "\"}]";
    };
    const std::string edit = "{\"changes\":{" + edit_for(target, "changed") + "," +
                             edit_for(missing, "missing") + "}}";
    feed_apply_edit(client, transport, opened_target ? 99 : 98, edit);
    if (opened_target) save(workspace);
    check(read_file(target) == "changed value = 0;\n" && !fs::exists(missing),
          opened_target
              ? "部分 applyEdit：已打开文件保留真实修改且缺失文件不被伪造"
              : "部分 applyEdit：未打开成功文件也正确落盘且缺失文件被报告");
    check(transport.outgoing.find("\"applied\":false") != std::string::npos &&
              transport.outgoing.find("failureReason") != std::string::npos &&
              transport.outgoing.find("partial-missing.cpp") != std::string::npos,
          "含缺失文件的部分 applyEdit 回复 applied:false 与具体 failureReason");
    PositionPainter panel_view;
    workspace.draw(panel_view);
    check(painter_has_text(panel_view, "partial-missing.cpp") &&
              painter_has_text(panel_view, "文件不存在"),
          "部分失败时输出面板列出缺失文件及原因");
  }
}

void test_malformed_workspace_edit(const fs::path& root) {
  const fs::path source = root / "malformed-edit.cpp";
  write_file(source, "int value = 0;\n");
  ScriptedTransport transport;
  core::LspClient client;
  client.attach(&transport);
  ui::Workspace workspace(ui::Theme{});
  workspace.set_lsp_servers(&client, nullptr);
  client.start("mock", root.string());
  workspace.open_path(source.string());
  const std::string uri = core::path_to_uri(source.string());
  const std::vector<std::string> malformed = {
      "{}",
      "[{\"range\":{\"start\":{\"line\":0,\"character\":0},"
      "\"end\":{\"line\":0,\"character\":3}},\"newText\":0}]",
      "[{\"range\":{\"start\":{\"character\":0}},\"newText\":\"bad\"}]",
      "[{\"range\":{\"start\":{\"line\":1e300,\"character\":0},"
      "\"end\":{\"line\":0,\"character\":3}},\"newText\":\"bad\"}]",
      "null"};
  for (size_t i = 0; i < malformed.size(); ++i) {
    const std::string body =
        "{\"jsonrpc\":\"2.0\",\"id\":" + std::to_string(100 + i) +
        ",\"method\":\"workspace/applyEdit\",\"params\":{\"edit\":{\"changes\":{\"" + uri +
        "\":" + malformed[i] + "}}}}";
    transport.incoming += "Content-Length: " + std::to_string(body.size()) + "\r\n\r\n" + body;
    client.pump();
  }
  size_t failures = 0;
  for (size_t at = 0;
       (at = transport.outgoing.find("\"applied\":false", at)) != std::string::npos; ++at)
    ++failures;
  check(failures == malformed.size() && read_file(source) == "int value = 0;\n",
        "连续畸形 WorkspaceEdit 均安全拒绝且不改文档");

  const std::string valid =
      "{\"jsonrpc\":\"2.0\",\"id\":200,\"method\":\"workspace/applyEdit\","
      "\"params\":{\"edit\":{\"changes\":{\"" + uri +
      "\":[{\"range\":{\"start\":{\"line\":0,\"character\":0},"
      "\"end\":{\"line\":0,\"character\":3}},\"newText\":\"changed\"}]}}}}";
  transport.incoming += "Content-Length: " + std::to_string(valid.size()) + "\r\n\r\n" + valid;
  client.pump();
  save(workspace);
  check(read_file(source) == "changed value = 0;\n" &&
            transport.outgoing.find("\"applied\":true") != std::string::npos,
        "拒绝畸形请求后仍能应用下一条正常编辑");
}

void test_apply_workspace_edit_unopened_files(const fs::path& root) {
  for (bool document_changes : {false, true}) {
    const fs::path project = root / (document_changes ? "wsedit-unopened-docchanges"
                                                      : "wsedit-unopened-changes");
    const fs::path opened = project / "decl.cpp";
    const fs::path unopened = project / "use.cpp";
    write_file(opened, "int old_name = 0;\n");
    write_file(unopened, "return old_name;\n");
    ScriptedTransport transport;
    core::LspClient client;
    client.attach(&transport);
    ui::Workspace workspace(ui::Theme{});
    workspace.set_metrics(8, 16, 20, 15);
    workspace.resize(1280, 860);
    workspace.set_lsp_servers(&client, nullptr);
    workspace.open_path(opened.string());
    client.start("mock", project.string());
    const std::string uri_a =
        core::path_to_uri(core::from_path(fs::absolute(opened).lexically_normal()));
    const std::string uri_b =
        core::path_to_uri(core::from_path(fs::absolute(unopened).lexically_normal()));
    const std::string edit_a = edit_json(0, 4, 0, 12, "new_name");
    const std::string edit_b = edit_json(0, 7, 0, 15, "new_name");
    const std::string edit =
        document_changes
            ? "{\"documentChanges\":[{\"textDocument\":{\"uri\":\"" + uri_a +
                  "\",\"version\":1},\"edits\":[" + edit_a +
                  "]},{\"textDocument\":{\"uri\":\"" + uri_b + "\",\"version\":1},\"edits\":[" +
                  edit_b + "]}]}"
            : "{\"changes\":{\"" + uri_a + "\":[" + edit_a + "],\"" + uri_b + "\":[" + edit_b +
                  "]}}";
    feed_apply_edit(client, transport, document_changes ? 311 : 310, edit);
    check(transport.outgoing.find("\"applied\":true") != std::string::npos &&
              transport.outgoing.find("failureReason") == std::string::npos,
          document_changes ? "documentChanges 跨文件重命名同时改已打开与未打开文件"
                           : "changes 跨文件重命名同时改已打开与未打开文件");
    check(workspace.tab_count() == 1, "应用 WorkspaceEdit 不会为未打开文件新建标签");
    check(read_file(unopened) == "return new_name;\n",
          "未打开文件的重命名结果立即原子落盘");
    check(workspace.dirty(), "已打开文件的重命名结果进入内存文档等待保存");
    save(workspace);
    check(read_file(opened) == "int new_name = 0;\n",
          "已打开文件保存后与未打开文件保持一致");
    workspace.open_path(unopened.string());
    MemoryClipboard clipboard;
    workspace.set_clipboard(&clipboard);
    ui::KeyEvent select_all;
    select_all.ctrl = true;
    select_all.code = 'a';
    workspace.key(select_all);
    ui::KeyEvent copy;
    copy.ctrl = true;
    copy.code = 'c';
    workspace.key(copy);
    check(workspace.tab_count() == 2 && clipboard.value == "return new_name;\n",
          "之后打开未打开文件能直接读到已落盘的修改");
  }
}

void test_apply_workspace_edit_unopened_encoding(const fs::path& root) {
  const fs::path project = root / "wsedit-encoding";
  const fs::path legacy = project / "legacy.hpp";
  const std::string original = std::string("\xEF\xBB\xBF") +
                               "// 中文注释\r\n"
                               "int old_name = 0; // 中文\r\n"
                               "const char* s = \"你好\";\r\n";
  write_file(legacy, original);
  ScriptedTransport transport;
  core::LspClient client;
  client.attach(&transport);
  ui::Workspace workspace(ui::Theme{});
  workspace.set_metrics(8, 16, 20, 15);
  workspace.resize(1280, 860);
  workspace.set_lsp_servers(&client, nullptr);
  client.start("mock", project.string());
  const std::string uri =
      core::path_to_uri(core::from_path(fs::absolute(legacy).lexically_normal()));
  const std::string edit = "{\"changes\":{\"" + uri + "\":[" +
                           edit_json(1, 4, 1, 12, "new_name") + "," +
                           edit_json(2, 17, 2, 19, "世界") + "]}}";
  feed_apply_edit(client, transport, 312, edit);
  const std::string expected = std::string("\xEF\xBB\xBF") +
                               "// 中文注释\r\n"
                               "int new_name = 0; // 中文\r\n"
                               "const char* s = \"世界\";\r\n";
  check(transport.outgoing.find("\"applied\":true") != std::string::npos &&
            transport.outgoing.find("failureReason") == std::string::npos,
        "未打开文件编辑有效");
  check(read_file(legacy) == expected,
        "未打开文件的 CRLF/UTF-8 BOM 与非 ASCII UTF-16 范围编辑后保持编码和行尾");
}

void test_apply_workspace_edit_unopened_failures(const fs::path& root) {
  {
    const fs::path project = root / "wsedit-missing-unopened";
    const fs::path opened = project / "opened.cpp";
    const fs::path unopened = project / "unopened.cpp";
    const fs::path missing = project / "missing.cpp";
    const fs::path binary = project / "binary.bin";
    const std::string binary_bytes("BIN\0DATA\x01\x02", 10);
    write_file(opened, "int a = 0;\n");
    write_file(unopened, "int b = 0;\n");
    write_file(binary, binary_bytes);
    ScriptedTransport transport;
    core::LspClient client;
    client.attach(&transport);
    ui::Workspace workspace(ui::Theme{});
    workspace.set_metrics(8, 16, 20, 15);
    workspace.resize(1280, 860);
    workspace.set_lsp_servers(&client, nullptr);
    workspace.open_path(opened.string());
    client.start("mock", project.string());
    const std::string uri_open =
        core::path_to_uri(core::from_path(fs::absolute(opened).lexically_normal()));
    const std::string uri_unopened =
        core::path_to_uri(core::from_path(fs::absolute(unopened).lexically_normal()));
    const std::string uri_missing =
        core::path_to_uri(core::from_path(fs::absolute(missing).lexically_normal()));
    const std::string uri_binary =
        core::path_to_uri(core::from_path(fs::absolute(binary).lexically_normal()));
    const std::string edit =
        "{\"changes\":{\"" + uri_open + "\":[" + edit_json(0, 4, 0, 5, "x") + "],\"" +
        uri_unopened + "\":[" + edit_json(0, 4, 0, 5, "y") + "],\"" + uri_missing + "\":[" +
        edit_json(0, 4, 0, 5, "z") + "],\"" + uri_binary + "\":[" +
        edit_json(0, 0, 0, 3, "BAD") + "]}}";
    feed_apply_edit(client, transport, 301, edit);
    save(workspace);
    check(read_file(opened) == "int x = 0;\n" && read_file(unopened) == "int y = 0;\n" &&
              !fs::exists(missing) && read_file(binary) == binary_bytes,
          "部分失败的 WorkspaceEdit 保留已成功文件的修改且不碰二进制文件");
    check(transport.outgoing.find("\"id\":301") != std::string::npos &&
              transport.outgoing.find("\"applied\":false") != std::string::npos &&
              transport.outgoing.find("failureReason") != std::string::npos &&
              transport.outgoing.find("missing.cpp") != std::string::npos &&
              transport.outgoing.find("binary.bin") != std::string::npos,
          "缺少未打开文件或二进制文件时 applyEdit 回复 applied:false 与 failureReason");
    PositionPainter panel_view;
    workspace.draw(panel_view);
    check(painter_has_text(panel_view, "missing.cpp") &&
              painter_has_text(panel_view, "文件不存在") &&
              painter_has_text(panel_view, "binary.bin") &&
              painter_has_text(panel_view, "不是文本文件"),
          "部分失败时输出面板列出未更新文件及原因");
  }
  {
    const fs::path project = root / "wsedit-save-fail";
    const fs::path opened = project / "opened.cpp";
    const fs::path good = project / "good.cpp";
    const fs::path bad = project / "readonly.cpp";
    write_file(opened, "int a = 0;\n");
    write_file(good, "int b = 0;\n");
    write_file(bad, "int c = 0;\n");
    ScriptedTransport transport;
    core::LspClient client;
    client.attach(&transport);
    ui::Workspace workspace(ui::Theme{});
    workspace.set_metrics(8, 16, 20, 15);
    workspace.resize(1280, 860);
    workspace.set_lsp_servers(&client, nullptr);
    workspace.open_path(opened.string());
    client.start("mock", project.string());
    const std::string uri_open =
        core::path_to_uri(core::from_path(fs::absolute(opened).lexically_normal()));
    const std::string uri_good =
        core::path_to_uri(core::from_path(fs::absolute(good).lexically_normal()));
    const std::string uri_bad =
        core::path_to_uri(core::from_path(fs::absolute(bad).lexically_normal()));
    const std::string edit =
        "{\"documentChanges\":[{\"textDocument\":{\"uri\":\"" + uri_open +
        "\"},\"edits\":[" + edit_json(0, 4, 0, 5, "x") +
        "]},{\"textDocument\":{\"uri\":\"" + uri_good + "\"},\"edits\":[" +
        edit_json(0, 4, 0, 5, "y") + "]},{\"textDocument\":{\"uri\":\"" + uri_bad +
        "\"},\"edits\":[" + edit_json(0, 4, 0, 5, "z") + "]}]}";
    struct WriterGuard {
      ~WriterGuard() { core::Document::set_writer(core::Document::Writer{}); }
    } writer_guard;
    core::Document::set_writer([](const std::string& path, const std::string& bytes) {
      if (path.find("readonly.cpp") != std::string::npos)
        throw std::runtime_error("模拟只读文件保存失败");
      if (!core::write_all(path, bytes)) throw std::runtime_error("模拟写入失败");
    });
    feed_apply_edit(client, transport, 302, edit);
    core::Document::set_writer(core::Document::Writer{});
    save(workspace);
    check(read_file(opened) == "int x = 0;\n" && read_file(good) == "int y = 0;\n" &&
              read_file(bad) == "int c = 0;\n",
          "未打开文件保存失败时保留其它已成功文件且不破坏失败文件");
    check(transport.outgoing.find("\"id\":302") != std::string::npos &&
              transport.outgoing.find("\"applied\":false") != std::string::npos &&
              transport.outgoing.find("readonly.cpp") != std::string::npos &&
              transport.outgoing.find("保存失败") != std::string::npos,
          "未打开文件保存失败时 applyEdit 回复 applied:false 与保存失败原因");
    PositionPainter panel_view;
    workspace.draw(panel_view);
    check(painter_has_text(panel_view, "readonly.cpp") &&
              painter_has_text(panel_view, "保存失败"),
          "未打开文件保存失败时面板列出失败文件与原因");
  }
}

void test_apply_workspace_edit_opened_path_equivalence(const fs::path& root) {
  const std::string original = "int old_name = 0;\n";
  const std::string expected = "int new_name = 0;\n";
  auto run_case = [&](const fs::path& project, const fs::path& open_path,
                      const fs::path& edit_path, bool document_changes, const char* label) {
    const fs::path disk_path = fs::weakly_canonical(open_path);
    ScriptedTransport transport;
    core::LspClient client;
    client.attach(&transport);
    ui::Workspace workspace(ui::Theme{});
    workspace.set_metrics(8, 16, 20, 15);
    workspace.resize(1280, 860);
    workspace.set_lsp_servers(&client, nullptr);
    workspace.open_path(open_path.string());
    client.start("mock", project.string());
    const std::string uri = core::path_to_uri(core::from_path(edit_path));
    const std::string change = edit_json(0, 4, 0, 12, "new_name");
    const std::string edit =
        document_changes
            ? "{\"documentChanges\":[{\"textDocument\":{\"uri\":\"" + uri +
                  "\",\"version\":1},\"edits\":[" + change + "]}]}"
            : "{\"changes\":{\"" + uri + "\":[" + change + "]}}";
    int writes = 0;
    struct WriterGuard {
      ~WriterGuard() { core::Document::set_writer(core::Document::Writer{}); }
    } writer_guard;
    core::Document::set_writer([&](const std::string& temp, const std::string& bytes) {
      ++writes;
      if (!core::write_all(temp, bytes)) throw std::runtime_error("模拟写入失败");
    });
    feed_apply_edit(client, transport, document_changes ? 342 : 341, edit);
    MemoryClipboard clipboard;
    workspace.set_clipboard(&clipboard);
    ui::KeyEvent select_all;
    select_all.ctrl = true;
    select_all.code = 'a';
    workspace.key(select_all);
    ui::KeyEvent copy;
    copy.ctrl = true;
    copy.code = 'c';
    workspace.key(copy);
    check(transport.outgoing.find("\"applied\":true") != std::string::npos &&
              transport.outgoing.find("failureReason") == std::string::npos &&
              workspace.tab_count() == 1 && workspace.dirty() &&
              clipboard.value == expected,
          (std::string(label) + "：修改落在已打开内存文档且不新建标签").c_str());
    check(writes == 0 && read_file(disk_path) == original,
          (std::string(label) + "：保存前不写磁盘").c_str());
    save(workspace);
    check(writes == 1 && !workspace.dirty() && read_file(disk_path) == expected,
          (std::string(label) + "：保存时仅写盘一次").c_str());
  };

  for (bool document_changes : {false, true}) {
    const fs::path project =
        root / (document_changes ? "wsedit-path-lex-docchanges" : "wsedit-path-lex-changes");
    const fs::path source = project / "src.cpp";
    fs::create_directories(project / "nested");
    write_file(source, original);
    const fs::path variant = project / "nested" / ".." / "." / "src.cpp";
    run_case(project, source, variant, document_changes,
             document_changes ? "路径 ./.. 等价 documentChanges" : "路径 ./.. 等价 changes");
  }
  bool symlink_skipped = false;
  for (bool document_changes : {false, true}) {
    const fs::path project =
        root / (document_changes ? "wsedit-path-link-docchanges" : "wsedit-path-link-changes");
    const fs::path source = project / "src.cpp";
    const fs::path link = project / "alias.cpp";
    fs::create_directories(project);
    write_file(source, original);
    if (!symlink_skipped) {
      std::error_code link_ec;
      fs::create_symlink(source, link, link_ec);
      if (link_ec || !fs::exists(link)) {
        symlink_skipped = true;
        std::printf("SKIP 当前系统不允许创建符号链接，跳过 WorkspaceEdit 符号链接用例\n");
      }
    }
    if (symlink_skipped) continue;
    if (document_changes)
      run_case(project, link, source, true, "符号链接 documentChanges");
    else
      run_case(project, source, link, false, "符号链接 changes");
  }
}

void test_long_line_cairo_render(const fs::path& root) {
  const fs::path source = root / "long-line.cpp";
  write_file(source, std::string(1024 * 1024, 'a'));
  cairo_surface_t* surface = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, 1280, 860);
  cairo_t* cr = cairo_create(surface);
  ui::CairoPainter painter(cr, 1280, 860, 15);
  ui::Workspace workspace(ui::resolve_theme("Quanta Light"));
  workspace.set_metrics(painter.advance(), painter.advance_wide(), painter.line_height(),
                        painter.ascent());
  workspace.resize(1280, 860);
  workspace.open_path(source.string());
  ui::KeyEvent end;
  end.key = ui::Key::End;
  workspace.key(end);
  workspace.draw(painter);
  const auto begin = std::chrono::steady_clock::now();
  for (int i = 0; i < 20; ++i) workspace.draw(painter);
  const double ms = std::chrono::duration<double, std::milli>(
                        std::chrono::steady_clock::now() - begin).count();
  std::printf("     1 MiB 长行真实 Cairo 绘制 20 帧耗时=%.2f ms\n", ms);
  const bool ok = cairo_surface_write_to_png(surface, "build/agent/long-line-editor.png") ==
                  CAIRO_STATUS_SUCCESS;

  ui::KeyEvent wrap;
  wrap.alt = true;
  wrap.code = 'z';
  const auto wrap_begin = std::chrono::steady_clock::now();
  workspace.key(wrap);
  workspace.draw(painter);
  const double wrap_ms = std::chrono::duration<double, std::milli>(
                             std::chrono::steady_clock::now() - wrap_begin)
                             .count();
  std::printf("     1 MiB 长行开启自动换行耗时=%.2f ms\n", wrap_ms);
  const double frame_budget = running_ci() ? 200.0 : 16.7;
  check(wrap_ms < frame_budget, "1 MiB 长行开启自动换行保持单帧预算");

  ui::KeyEvent home;
  home.ctrl = true;
  home.key = ui::Key::Home;
  workspace.key(home);
  workspace.draw(painter);
  std::vector<double> frames;
  for (int i = 0; i < 60; ++i) {
    std::this_thread::sleep_for(std::chrono::milliseconds(2));
    const auto frame_begin = std::chrono::steady_clock::now();
    workspace.scroll_at(600, 400, 3);
    workspace.draw(painter);
    frames.push_back(std::chrono::duration<double, std::milli>(
                         std::chrono::steady_clock::now() - frame_begin)
                         .count());
  }
  std::sort(frames.begin(), frames.end());
  const double median = frames[frames.size() / 2];
  std::printf("     1 MiB 长行换行滚动：中位 %.2f ms，p95 %.2f ms\n", median,
              frames[static_cast<size_t>(frames.size() * 95 / 100)]);
  check(median < frame_budget, "1 MiB 长行换行后连续滚动保持帧预算");
  const bool wrapped = cairo_surface_write_to_png(surface, "build/agent/long-line-wrapped.png") ==
                       CAIRO_STATUS_SUCCESS;
  cairo_destroy(cr);
  cairo_surface_destroy(surface);
  check(ok && wrapped, "超长行真实 Cairo 连续绘制");
}

void test_hundredk_scroll_performance(const fs::path& root) {
  const fs::path source = root / "hundredk.cpp";
  std::string text;
  text.reserve(100000 * 32);
  for (int i = 0; i < 100000; ++i) {
    if (i % 1000 == 0)
      text += "const char* wrapped = \"" + std::string(240, 'x') + "\";\n";
    else
      text += "const int value" + std::to_string(i) + " = " + std::to_string(i) + ";\n";
  }
  write_file(source, text);
  cairo_surface_t* surface = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, 1280, 860);
  cairo_t* cr = cairo_create(surface);
  ui::CairoPainter painter(cr, 1280, 860, 15);
  ui::Workspace workspace(ui::resolve_theme("Quanta Light"));
  workspace.set_metrics(painter.advance(), painter.advance_wide(), painter.line_height(),
                        painter.ascent());
  workspace.resize(1280, 860);
  workspace.open_path(source.string());
  workspace.draw(painter);  // 预热字体与首帧缓存，不计入连续滚动。
  const double budget = running_ci() ? 200.0 : 16.7;
  const auto scroll = [&](const char* label) {
    std::vector<double> frames;
    for (int i = 0; i < 180; ++i) {
      std::this_thread::sleep_for(std::chrono::milliseconds(2));
      const auto begin = std::chrono::steady_clock::now();
      workspace.scroll_at(600, 400, 3);
      workspace.draw(painter);
      frames.push_back(std::chrono::duration<double, std::milli>(
                           std::chrono::steady_clock::now() - begin)
                           .count());
    }
    std::sort(frames.begin(), frames.end());
    const double median = frames[frames.size() / 2];
    const double p95 = frames[static_cast<size_t>(frames.size() * 95 / 100)];
    std::printf("     %s：中位 %.2f ms，p95 %.2f ms，最大 %.2f ms\n", label, median, p95,
                frames.back());
    check(median < budget, label);
  };
  scroll("10 万行普通滚动保持 60fps 中位帧预算");

  ui::KeyEvent wrap;
  wrap.alt = true;
  wrap.code = 'z';
  auto begin = std::chrono::steady_clock::now();
  workspace.key(wrap);
  workspace.draw(painter);
  double action_ms = std::chrono::duration<double, std::milli>(
                         std::chrono::steady_clock::now() - begin)
                         .count();
  std::printf("     10 万行开启自动换行：%.2f ms\n", action_ms);
  check(action_ms < budget, "10 万行开启自动换行保持单帧预算");
  scroll("10 万行自动换行滚动保持 60fps 中位帧预算");

  begin = std::chrono::steady_clock::now();
  workspace.text("// rebuild visual index\n");
  workspace.draw(painter);
  action_ms = std::chrono::duration<double, std::milli>(
                  std::chrono::steady_clock::now() - begin)
                  .count();
  std::printf("     10 万行编辑并重建视觉行索引：%.2f ms\n", action_ms);
  check(action_ms < budget, "10 万行编辑重建保持单帧预算");
  const bool rendered = cairo_surface_write_to_png(surface, "build/agent/hundredk-scroll.png") ==
                        CAIRO_STATUS_SUCCESS;
  cairo_destroy(cr);
  cairo_surface_destroy(surface);
  check(rendered, "10 万行换行编辑后的真实 Cairo 渲染");
}

void test_terminal_output_performance() {
  cairo_surface_t* surface = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, 1280, 400);
  cairo_t* cr = cairo_create(surface);
  ui::CairoPainter painter(cr, 1280, 400, 15);
  ui::Terminal terminal;
  terminal.set_visible(true);
  terminal.set_metrics(painter.advance(), painter.advance_wide(), painter.line_height(),
                       painter.ascent());
  terminal.resize({0, 0, 1280, 400});
  std::vector<double> frames;
  for (int frame = 0; frame < 180; ++frame) {
    std::string chunk;
    for (int row = 0; row < 64; ++row) {
      chunk += "line " + std::to_string(frame * 64 + row) +
               " \x1b[31merror\x1b[0m payload payload payload\n";
    }
    const auto begin = std::chrono::steady_clock::now();
    terminal.feed(chunk);
    terminal.draw(painter, ui::resolve_theme("Quanta Dark"));
    frames.push_back(std::chrono::duration<double, std::milli>(
                         std::chrono::steady_clock::now() - begin)
                         .count());
  }
  std::sort(frames.begin(), frames.end());
  const double median = frames[frames.size() / 2];
  const double p95 = frames[static_cast<size_t>(frames.size() * 95 / 100)];
  std::printf("     终端持续输出 180 帧：中位 %.2f ms，p95 %.2f ms，最大 %.2f ms，缓冲 %.1f KiB\n",
              median, p95, frames.back(), terminal.buffered_bytes() / 1024.0);
  const bool rendered = cairo_surface_write_to_png(surface, "build/agent/terminal-stream.png") ==
                        CAIRO_STATUS_SUCCESS;
  cairo_destroy(cr);
  cairo_surface_destroy(surface);
  check(rendered && median < (running_ci() ? 200.0 : 16.7) &&
                terminal.buffered_bytes() <= ui::Terminal::kMaxBufferBytes,
        "终端持续输出保持帧预算和缓冲上限");
}

void test_debug_panel_rendering() {
  cairo_surface_t* surface = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, 240, 600);
  cairo_t* cr = cairo_create(surface);
  {
    ui::CairoPainter painter(cr, 240, 600, 15);
    ui::DebugPanel panel;
  panel.set_metrics(painter.advance(), painter.advance_wide(), painter.line_height(),
                    painter.ascent());
  panel.resize({0, 0, 240, 600});
  panel.set_visible(true);
  panel.set_breakpoints({
      {"main.cpp", "main.cpp", 3, "", "输出 value 与一个很长很长的日志消息用于检查省略"},
      {"other.cpp", "other.cpp", 9, "value == 42 且条件文本也需要被截断", ""}});
  panel.set_exception_flags(true, false);
  panel.set_variables({
      {"value", "42", "int"},
      {"long_variable_name_for_layout", "一段很长很长的变量值用于检查面板边界", "std::string"},
      {"result", "success", "std::string"}});
  panel.set_watches({
      {"value", "42"},
      {"long_expression_name", "另一段很长很长的监视结果用于检查文本重叠"}});
  std::vector<core::DapFrame> frames;
  for (int i = 0; i < 12; ++i) {
    frames.push_back({i, i == 0 ? "main" : "very_long_function_name_for_stack_layout",
                      "debug-panel.cpp", i + 1});
  }
    panel.set_frames(frames);
    ui::Theme theme = ui::resolve_theme("Quanta Light");
    panel.draw(painter, theme);
    panel.scroll(3);
    check(panel.mouse_down(20, 560) >= 0, "调试面板滚动后调用栈点击命中正确");
  }
  const bool ok = cairo_surface_write_to_png(surface, "build/agent/debug-panel.png") ==
                  CAIRO_STATUS_SUCCESS;
  cairo_destroy(cr);
  cairo_surface_destroy(surface);
  check(ok, "调试面板长文本真实 Cairo 渲染");
}

void test_font_face_lifecycle_stress() {
  bool ok = true;
  for (int i = 0; i < 100; ++i) {
    cairo_surface_t* surface = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, 320, 100);
    cairo_t* cr = cairo_create(surface);
    const double size = 10 + i % 20;
    {
      ui::CairoPainter painter(cr, 320, 100, size);
      painter.text(12, 40, "中文 abc 😀", ui::Color::hex(0x202020));
      painter.icon(12, 75, "\uf750", size, ui::Color::hex(0x3478c8));
      ok = ok && painter.text_width("中文") > 0;
    }
    ok = ok && cairo_status(cr) == CAIRO_STATUS_SUCCESS;
    if (i == 99)
      ok = ok && cairo_surface_write_to_png(surface, "build/agent/font-stress.png") ==
                     CAIRO_STATUS_SUCCESS;
    cairo_destroy(cr);
    cairo_surface_destroy(surface);
  }
  check(ok, "多字号字体引用反复创建销毁保持稳定");
}

void test_tree_multi_delete_via_context_menu(const fs::path& root) {
  const fs::path dir = root / "tree-multi-del";
  write_file(dir / "a.log", "a\n");
  write_file(dir / "b.log", "b\n");
  write_file(dir / "c.log", "c\n");
  ui::Workspace ws(ui::Theme{});
  ws.set_metrics(8, 16, 20, 15);
  ws.resize(1280, 860);
  ws.open_folder(dir.string());
  const auto tree_row = [&](const std::string& name) {
    PositionPainter p;
    ws.draw(p);
    for (const auto& e : p.entries)
      if (e.x < 288.0 && e.text == name) return e;
    return PositionPainter::Entry{};
  };
  const auto click_menu_item = [&](const std::string& label) {
    PositionPainter p;
    ws.draw(p);
    for (const auto& e : p.entries)
      if (e.text == label) {
        ws.mouse_down(e.x + p.text_width(e.text) * 0.5, e.baseline - 7, false);
        return true;
      }
    return false;
  };
  const auto a = tree_row("a.log");
  const auto b = tree_row("b.log");
  check(!a.text.empty() && !b.text.empty(), "文件树列出待删文件");
  ws.mouse_down(a.x + 1, a.baseline - 6, false);
  ws.mouse_down(b.x + 1, b.baseline - 6, false, false, true);
  ws.right_click(b.x + 1, b.baseline - 6);
  PositionPainter menu;
  ws.draw(menu);
  check(painter_has_exact(menu, "删除 2 个项目"),
        "Ctrl 多选后右键菜单给出批量删除");
  check(click_menu_item("删除 2 个项目"), "点击批量删除菜单项");
  check(click_menu_item("永久删除"), "确认批量删除");
  check(!fs::exists(dir / "a.log") && !fs::exists(dir / "b.log") && fs::exists(dir / "c.log"),
        "Ctrl 多选的两个文件都被删除，未选中的保持不动");
}

void test_tree_compare_selected_files(const fs::path& root) {
  const fs::path dir = root / "tree-compare";
  write_file(dir / "left.txt", "int value = 1;\n");
  write_file(dir / "right.txt", "int value = 2;\n");
  write_file(dir / "other.txt", "int value = 3;\n");
  ui::Workspace ws(ui::Theme{});
  ws.set_metrics(8, 16, 20, 15);
  ws.resize(1280, 860);
  ws.open_folder(dir.string());
  const auto tree_row = [&](const std::string& name) {
    PositionPainter p;
    ws.draw(p);
    for (const auto& e : p.entries)
      if (e.x < 288.0 && e.text == name) return e;
    return PositionPainter::Entry{};
  };
  const auto left = tree_row("left.txt");
  const auto right = tree_row("right.txt");
  check(!left.text.empty() && !right.text.empty(), "文件对比：文件树列出两个待比较文件");
  if (left.text.empty() || right.text.empty()) return;
  ws.mouse_down(left.x + 1, left.baseline - 6, false);
  ws.mouse_down(right.x + 1, right.baseline - 6, false, false, true);
  ws.right_click(right.x + 1, right.baseline - 6);
  PositionPainter menu;
  ws.draw(menu);
  PositionPainter::Entry compare{};
  for (const auto& e : menu.entries) {
    if (e.text == "比较所选两个文件") {
      compare = e;
      break;
    }
  }
  check(!compare.text.empty(), "文件对比：Ctrl 选中两个文件后右键菜单提供比较");
  if (compare.text.empty()) return;
  ws.mouse_down(compare.x + 2, compare.baseline - menu.ascent() + menu.line_height() / 2,
                false);
  ws.mouse_up(compare.x + 2, compare.baseline - menu.ascent() + menu.line_height() / 2);
  check(ws.title().find("left.txt ↔ right.txt") != std::string::npos,
        "文件对比：点击菜单后打开两个文件的Git式并排对比");
}

void test_disk_reload_safety(const fs::path& root) {
  const fs::path clean = root / "disk-clean.txt";
  write_file(clean, "before\n");
  {
    ui::Workspace workspace(ui::Theme{});
    workspace.open_path(clean.string());
    write_external(clean, "external clean\n");
    check(workspace.disk_tick(), "干净文档检测到外部修改并重载");
    save(workspace);
    check(read_file(clean) == "external clean\n", "干净文档重载后使用磁盘新内容");
  }
  const fs::path dirty = root / "disk-dirty.txt";
  write_file(dirty, "before\n");
  {
    ui::Workspace workspace(ui::Theme{});
    workspace.open_path(dirty.string());
    workspace.text("local unsaved\n");
    write_external(dirty, "external while dirty\n");
    check(workspace.disk_tick() && workspace.dirty(),
          "外部修改立即提醒但不会重载覆盖未保存文档");
    workspace.save_settings();
    check(read_file(dirty) == "external while dirty\n",
          "脏文档保护不会擅自覆盖外部文件");
    bool recovered = false;
    std::error_code recovery_ec;
    for (const auto& entry :
         fs::directory_iterator(core::io_path(workspace.recovery_dir_path()), recovery_ec))
      if (entry.is_regular_file() &&
          read_file(entry.path()).find("local unsaved") != std::string::npos)
        recovered = true;
    check(recovered, "未保存内容仍保留在恢复快照中");
  }

  const fs::path warned = root / "disk-warning.txt";
  write_file(warned, "before\n");
  {
    ui::Workspace workspace(ui::Theme{});
    workspace.resize(1280, 860);
    workspace.open_path(warned.string());
    const auto warning_count = [&workspace] {
      ToastPainter painter;
      workspace.draw(painter);
      return std::count_if(painter.texts.begin(), painter.texts.end(), [](const std::string& text) {
        return text.find("在磁盘上已更改") != std::string::npos;
      });
    };
    workspace.text("first local\n");
    write_external(warned, "first external\n");
    workspace.disk_tick();
    const int first_count = warning_count();
    save(workspace);
    workspace.text("second local\n");
    write_external(warned, "second external\n");
    std::this_thread::sleep_for(std::chrono::milliseconds(2100));
    workspace.disk_tick();
    check(first_count == 1 && warning_count() == 2,
          "保存后再次外部修改仍会重新提醒");
  }

  const fs::path live = root / "live.log";
  {
    std::string content;
    for (int i = 0; i < 400; ++i) content += "L" + std::to_string(i) + "\n";
    write_file(live, content);
    ui::Workspace workspace(ui::Theme{});
    workspace.set_metrics(9.0, 18.0, 20.0, 15.0);
    workspace.resize(1280, 860);
    workspace.open_path(live.string());
    workspace.set_smooth_scroll_default(false);
    for (int i = 0; i < 10; ++i) workspace.scroll_at(600, 400, 6.0, false);
    const int row_before = workspace.active_scroll_row();
    check(row_before >= 30, "日志滚动到中段");
    write_external(live, content + "appended tail\n");
    check(workspace.disk_tick(), "日志追加触发外部重载");
    check(workspace.active_scroll_row() == row_before,
          "日志实时重载后视口停在原行，不跳回第一行");
    {
      ToastPainter tp;
      workspace.draw(tp);
      check(std::none_of(tp.texts.begin(), tp.texts.end(),
                         [](const std::string& s) {
                           return s.find("重新加载") != std::string::npos;
                         }),
            "日志实时重载静默进行，不再每次弹「已重新加载」气泡");
    }
  }

  const fs::path deleted = root / "disk-deleted.txt";
  write_file(deleted, "original\n");
  {
    ui::Workspace workspace(ui::Theme{});
    workspace.resize(1280, 860);
    workspace.open_path(deleted.string());
    workspace.text("local before delete\n");
    std::error_code ec;
    fs::remove(deleted, ec);
    check(ec == std::error_code{} && workspace.disk_tick(),
          "外部删除立即触发界面提醒");
    ToastPainter painter;
    workspace.draw(painter);
    check(std::count_if(painter.texts.begin(), painter.texts.end(), [](const std::string& text) {
            return text.find("已从磁盘删除") != std::string::npos;
          }) == 1,
          "外部删除提示明确保留编辑器内容");
    save(workspace);
    check(read_file(deleted) == "local before delete\noriginal\n",
          "外部删除后保存可用未丢失内容重建文件");
  }

  const fs::path forced = root / "disk-forced.txt";
  write_file(forced, "one\n");
  {
    ui::Workspace workspace(ui::Theme{});
    workspace.open_path(forced.string());
    workspace.disk_tick();
    check(!workspace.disk_tick(), "2s 内第二次 disk_tick 被节流");
    write_external(forced, "two\n");
    workspace.force_disk_refresh();
    check(workspace.disk_tick(), "目录监听触发后强制刷新绕过 2s 节流");
    check(read_file(forced) == "two\n", "强制刷新后载入磁盘新内容");
  }
}

void test_scm_workspace_generation(const fs::path& root) {
  const fs::path old_root = root / "scm-old";
  const fs::path new_root = root / "scm-new";
  write_file(old_root / "old.cpp", "old\n");
  write_file(new_root / "new.cpp", "new\n");
  write_file(new_root / "second.cpp", "second\n");
  std::atomic<bool> old_started{false};
  std::atomic<bool> new_started{false};
  std::atomic<bool> release_old{false};
  std::atomic<bool> release_new{false};
  ui::Workspace workspace(ui::Theme{});
  workspace.set_git_runner([&](const std::string& command) {
    if (command.find(old_root.string()) != std::string::npos) {
      old_started = true;
      while (!release_old) std::this_thread::sleep_for(std::chrono::milliseconds(1));
      return std::string("## main\n?? old.cpp\n");
    }
    if (command.find(new_root.string()) != std::string::npos) {
      new_started = true;
      while (!release_new) std::this_thread::sleep_for(std::chrono::milliseconds(1));
      return std::string("## main\n?? new.cpp\n?? second.cpp\n");
    }
    return std::string();
  });
  workspace.open_folder(old_root.string());
  for (int i = 0; i < 2000 && !old_started; ++i)
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
  workspace.open_folder(new_root.string());
  release_old = true;
  for (int i = 0; i < 2000 && !new_started; ++i) {
    workspace.poll_scm();
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
  }
  check(new_started && workspace.scm_change_count() == 0,
        "切换工作区后旧 Git 状态不落入新项目且补发刷新");
  release_new = true;
  for (int i = 0; i < 2000 && workspace.scm_change_count() != 2; ++i) {
    workspace.poll_scm();
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
  }
  check(workspace.scm_change_count() == 2, "新工作区自己的 Git 状态正常到达");
}

void test_scm_multi_root_refresh(const fs::path& root) {
  const fs::path main_root = root / "multi-main";
  const fs::path extra_root = root / "multi-extra";
  write_file(main_root / "main.cpp", "main\n");
  write_file(extra_root / "extra.cpp", "extra\n");
  std::atomic<int> main_statuses{0};
  std::atomic<int> extra_statuses{0};
  cairo_surface_t* surface = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, 1280, 860);
  cairo_t* cr = cairo_create(surface);
  ui::CairoPainter painter(cr, 1280, 860, 15);
  ui::Workspace workspace(ui::Theme{});
  workspace.set_metrics(painter.advance(), painter.advance_wide(), painter.line_height(),
                        painter.ascent());
  workspace.resize(1280, 860);
  workspace.set_git_runner([&](const std::string& command) {
    if (command.find(extra_root.string()) != std::string::npos) {
      ++extra_statuses;
      return std::string("?? extra.cpp\n");
    }
    ++main_statuses;
    return std::string("## main\n");
  });
  workspace.pick_folder = [&](const std::string&) { return extra_root.string(); };
  workspace.open_folder(main_root.string());
  for (int i = 0; i < 20; ++i) {
    workspace.poll_scm();
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
  }
  ui::KeyEvent commands;
  commands.ctrl = true;
  commands.shift = true;
  commands.code = 'p';
  workspace.key(commands);
  workspace.text("添加文件夹到工作区");
  ui::KeyEvent enter;
  enter.key = ui::Key::Enter;
  workspace.key(enter);
  for (int i = 0; i < 2000 && extra_statuses == 0; ++i) {
    workspace.poll_scm();
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
  }
  // Scm 面板的变更数只统计主根；新增根的状态显示在文件树徽标里。
  for (int i = 0; i < 20; ++i) {
    workspace.poll_scm();
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
  }
  check(extra_statuses > 0, "添加工作区目录后立即刷新新增根的 Git 状态");

  const int before_remove = main_statuses;
  workspace.right_click(60, 131);  // 多根树的第三行是新增根，前两项是主根及其文件。
  ui::KeyEvent down;
  down.key = ui::Key::Down;
  // 菜单项：新建文件、新建文件夹、图片浏览、复制路径、复制相对路径、从工作区移除。
  for (int i = 0; i < 5; ++i) workspace.key(down);
  workspace.key(enter);
  for (int i = 0; i < 2000 && main_statuses <= before_remove; ++i) {
    workspace.poll_scm();
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
  }
  check(read_file(core::io_path(workspace.state_file_path())).find("multi-extra") ==
            std::string::npos,
        "从工作区移除菜单删除新增根配置");
  check(main_statuses > before_remove && workspace.scm_change_count() == 0,
        "移除工作区目录后刷新剩余根的 Git 状态");
  cairo_destroy(cr);
  cairo_surface_destroy(surface);
}

void test_git_diff_does_not_block_open(const fs::path& root) {
  const fs::path source = root / "async-git.cpp";
  write_file(source, "int main() {}\n");
  std::atomic<bool> entered{false};
  std::atomic<bool> release{false};
  ui::Workspace workspace(ui::Theme{});
  workspace.set_git_runner([&](const std::string& command) {
    if (command.find(" diff -U0 ") == std::string::npos) return std::string();
    entered = true;
    while (!release) std::this_thread::sleep_for(std::chrono::milliseconds(1));
    return std::string();
  });
  const auto begin = std::chrono::steady_clock::now();
  workspace.open_path(source.string());
  const double elapsed = std::chrono::duration<double, std::milli>(
                             std::chrono::steady_clock::now() - begin)
                             .count();
  for (int i = 0; i < 2000 && !entered; ++i)
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
  check(entered && elapsed < 100.0, "打开文件不会被后台 git diff 阻塞");
  release = true;
  for (int i = 0; i < 100; ++i) {
    workspace.poll_git_marks();
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
  }
}

void test_git_diff_latest_request_wins(const fs::path& root) {
  std::mutex mutex;
  std::vector<std::string> commands;
  ui::Workspace workspace(ui::Theme{});
  workspace.set_git_runner([&](const std::string& command) {
    if (command.find(" diff -U0 ") == std::string::npos) return std::string();
    {
      std::lock_guard<std::mutex> lock(mutex);
      commands.push_back(command);
    }
    // 拉开两次请求的窗口，确保测试覆盖“忙碌期间来了新文件”的分支。
    std::this_thread::sleep_for(std::chrono::milliseconds(2));
    return std::string("@@ -0,0 +1 @@\n+new\n");
  });
  for (int i = 0; i < 24; ++i) {
    const fs::path source = root / ("async-" + std::to_string(i) + ".cpp");
    write_file(source, "int value" + std::to_string(i) + " = 0;\n");
    workspace.open_path(source.string());
  }
  bool applied = false;
  // 临界区只包住读 commands：sleep 时持锁会让后台线程 push 不进来，Linux 上偶发饿死。
  for (int i = 0; i < 5000 && !applied; ++i) {
    const bool changed = workspace.poll_git_marks();
    {
      std::lock_guard<std::mutex> lock(mutex);
      applied = changed && !commands.empty() &&
                commands.back().find("async-23.cpp") != std::string::npos;
    }
    if (!applied) std::this_thread::sleep_for(std::chrono::milliseconds(1));
  }
  if (!applied) {
    std::lock_guard<std::mutex> lock(mutex);
    std::printf("  [诊断] title=%s count=%zu back=%s\n", workspace.title().c_str(),
                commands.size(),
                commands.empty() ? "(none)" : commands.back().c_str());
  }
  check(applied && workspace.title().find("async-23.cpp") != std::string::npos,
        "快速打开文件后只应用最后一个后台 git diff 请求");
}

void test_git_diff_same_file_generation(const fs::path& root) {
  const fs::path source = root / "same-file-generation.cpp";
  write_file(source, "int value = 0;\n");
  std::atomic<int> calls{0};
  std::atomic<bool> release_first{false};
  std::atomic<bool> release_second{false};
  ui::Workspace workspace(ui::Theme{});
  workspace.set_git_runner([&](const std::string& command) {
    if (command.find(" diff -U0 ") == std::string::npos) return std::string();
    const int call = ++calls;
    if (call == 1)
      while (!release_first) std::this_thread::sleep_for(std::chrono::milliseconds(1));
    if (call == 2)
      while (!release_second) std::this_thread::sleep_for(std::chrono::milliseconds(1));
    return std::string("@@ -0,0 +1 @@\n+new\n");
  });
  workspace.open_path(source.string());
  for (int i = 0; i < 2000 && calls < 1; ++i)
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
  workspace.text("// new revision\n");
  save(workspace);  // 同一路径的第二次请求，在第一请求仍阻塞时入队。
  release_first = true;
  bool stale_applied = false;
  for (int i = 0; i < 2000 && calls < 2; ++i) {
    stale_applied = workspace.poll_git_marks() || stale_applied;
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
  }
  check(!stale_applied, "同文件的新请求等待时丢弃旧 git diff 结果");
  release_second = true;
  bool latest_applied = false;
  for (int i = 0; i < 2000 && !latest_applied; ++i) {
    latest_applied = workspace.poll_git_marks();
    if (!latest_applied) std::this_thread::sleep_for(std::chrono::milliseconds(1));
  }
  check(latest_applied, "同文件最新 git diff 结果正常应用");
}

void test_save_then_close_untitled(const fs::path& root) {
  const fs::path project = root / "save-close";
  fs::create_directories(project);
  const auto run = [&](bool native, const char* name) {
    const fs::path saved = project / name;
    std::string suggested;
    ui::Workspace workspace(ui::Theme{});
    workspace.open_folder(project.string());
    workspace.new_blank();
    workspace.text("save then close\n");
    if (native)
      workspace.pick_save_file = [&](const std::string& start) {
        suggested = start;
        return saved.string();
      };
    ui::KeyEvent close;
    close.ctrl = true;
    close.code = 'w';
    workspace.key(close);
    ui::KeyEvent enter;
    enter.key = ui::Key::Enter;
    workspace.key(enter);
    if (!native) {
      ui::KeyEvent all;
      all.ctrl = true;
      all.code = 'a';
      workspace.key(all);
      workspace.text(saved.string());
      workspace.key(enter);
    }
    check(read_file(saved) == "save then close\n",
          native ? "原生另存窗口保存未命名标签" : "自绘另存窗口保存未命名标签");
    check(workspace.title().find(name) == std::string::npos,
          native ? "原生另存成功后继续关闭标签" : "自绘另存成功后继续关闭标签");
    if (native)
      check(core::to_path(suggested).parent_path().lexically_normal() == project.lexically_normal(),
            "未命名文档的原生另存为从当前工作区开始");
  };
  run(true, "native.txt");
  run(false, "fallback.txt");

  const auto cancel = [&](bool native) {
    ui::Workspace workspace(ui::Theme{});
    workspace.open_folder(project.string());
    workspace.new_blank();
    workspace.text("do not close\n");
    if (native) workspace.pick_save_file = [](const std::string&) { return std::string(); };
    ui::KeyEvent close;
    close.ctrl = true;
    close.code = 'w';
    workspace.key(close);
    ui::KeyEvent enter;
    enter.key = ui::Key::Enter;
    workspace.key(enter);
    if (!native) {
      ui::KeyEvent escape;
      escape.key = ui::Key::Escape;
      workspace.key(escape);
    }
    check(workspace.dirty() && workspace.title().find("未命名") != std::string::npos,
          native ? "取消原生另存保留未命名标签" : "取消自绘另存保留未命名标签");
  };
  cancel(true);
  cancel(false);
}

void test_quit_never_discards_failed_saves(const fs::path& root) {
  const fs::path project = root / "quit-save-guard";
  const fs::path source = project / "readonly" / "readonly.txt";
  write_file(source, "original\n");
  {
    ui::Workspace workspace(ui::Theme{});
    workspace.open_path(source.string());
    workspace.text("unsaved\n");
    std::error_code ec;
#ifdef _WIN32
    fs::permissions(source, fs::perms::owner_write, fs::perm_options::remove, ec);
#else
    fs::permissions(source.parent_path(), fs::perms::owner_write, fs::perm_options::remove, ec);
#endif
    check(ec == std::error_code{}, "退出保存测试成功设置只读");
    workspace.request_quit();
    ui::KeyEvent enter;
    enter.key = ui::Key::Enter;
    workspace.key(enter);
    check(!workspace.quit(), "保存失败时全部保存并退出不会关闭程序");
    check(read_file(source) == "original\n", "退出保存失败不会覆盖原文件");
#ifdef _WIN32
    fs::permissions(source, fs::perms::owner_write, fs::perm_options::add, ec);
#else
    fs::permissions(source.parent_path(), fs::perms::owner_write, fs::perm_options::add, ec);
#endif
  }
  {
    ui::Workspace workspace(ui::Theme{});
    workspace.open_folder(project.string());
    workspace.new_blank();
    workspace.text("untitled\n");
    workspace.request_quit();
    ui::KeyEvent enter;
    enter.key = ui::Key::Enter;
    workspace.key(enter);
    check(!workspace.quit(), "未命名文档未保存时不会直接退出");
  }
}

void test_unicode_workspace(const fs::path& root, const std::string& original_config) {
  const fs::path project = root / core::to_path("中文工作区");
  const fs::path config = root / core::to_path("中文配置");
  const fs::path source = project / core::to_path("主程序.cpp");
  fs::create_directories(project);
  write_file(source, "中文路径\n");
  const std::string utf8_config = core::from_path(config);
  set_env("XDG_CONFIG_HOME", utf8_config.c_str());
  set_env("APPDATA", utf8_config.c_str());
  std::string proj_state_path;
  {
    ui::Workspace workspace(ui::Theme{});
    workspace.open_folder(core::from_path(project));
    workspace.open_or_focus(core::from_path(source));
    workspace.text("// restored\n");
    workspace.save_settings();
    proj_state_path = workspace.state_file_path();
  }
  check(fs::is_regular_file(config / "quanta" / "state.json"),
        "中文配置目录保存全局工作区状态");
  check(fs::is_regular_file(core::io_path(proj_state_path)),
        "中文工作区在配置目录保存项目设置和恢复数据");
  check(!fs::exists(project / ".quanta"), "中文工作区打开和保存不污染源码目录");
  {
    ui::Workspace workspace(ui::Theme{});
    workspace.open_folder(core::from_path(project));
    workspace.restore_session();
    save(workspace);
  }
  check(read_file(source) == "// restored\n中文路径\n", "中文工作区恢复并保存文档");
  set_env("XDG_CONFIG_HOME", original_config.c_str());
  set_env("APPDATA", original_config.c_str());
}

void test_tree_external_sync(const fs::path& root) {
  const fs::path project = root / core::to_path("文件树外部同步");
  const fs::path nested = project / core::to_path("展开目录");
  const fs::path added = project / core::to_path("新增 中文.cpp");
  const fs::path nested_added = nested / core::to_path("内部新增.py");
  write_file(nested / core::to_path("原始.cpp"), "keep\n");
  const auto visible = [](ui::Workspace& workspace, const std::string& label) {
    PositionPainter painter;
    workspace.draw(painter);
    return std::any_of(painter.entries.begin(), painter.entries.end(), [&](const auto& entry) {
      return entry.text == label && entry.x < 288;
    });
  };
  {
    ui::Workspace workspace(ui::Theme{});
    workspace.set_metrics(8, 16, 20, 15);
    workspace.resize(1280, 860);
    workspace.open_folder(core::from_path(project));
    check(visible(workspace, "原始.cpp") == false, "折叠目录不会提前展示内部文件");
    workspace.disk_tick();  // 空跑一轮文件树磁盘检测，确认稳态不重复刷新。
    std::this_thread::sleep_for(std::chrono::milliseconds(2100));
    check(!workspace.disk_tick(), "文件树稳定后没有磁盘变化时不重复刷新");
  }
  {
    ui::Workspace workspace(ui::Theme{});
    workspace.set_metrics(8, 16, 20, 15);
    workspace.resize(1280, 860);
    workspace.open_folder(core::from_path(project));
    visible(workspace, core::from_path(project.filename()));
    write_file(added, "external\n");
    check(workspace.disk_tick() && visible(workspace, "新增 中文.cpp"),
          "外部新增中文文件自动出现在文件树");
  }
  {
    ui::Workspace workspace(ui::Theme{});
    workspace.set_metrics(8, 16, 20, 15);
    workspace.resize(1280, 860);
    workspace.open_folder(core::from_path(project));
    visible(workspace, "新增 中文.cpp");
    std::error_code ec;
    fs::remove(added, ec);
    check(!ec && workspace.disk_tick() && !visible(workspace, "新增 中文.cpp"),
          "外部删除文件自动从文件树移除");
  }
  {
    ui::Workspace workspace(ui::Theme{});
    workspace.set_metrics(8, 16, 20, 15);
    workspace.resize(1280, 860);
    workspace.open_folder(core::from_path(project));
    PositionPainter painter;
    workspace.draw(painter);
    bool clicked = false;
    for (const auto& entry : painter.entries) {
      if (entry.text != "展开目录" || entry.x >= 288) continue;
      clicked = true;
      workspace.mouse_down(entry.x + 1,
                           entry.baseline - painter.ascent() + painter.line_height() / 2, false);
      break;
    }
    write_file(nested_added, "external = True\n");
    check(clicked && workspace.disk_tick() && visible(workspace, "内部新增.py"),
          "展开目录内的外部新增自动刷新且保持展开");
  }
  {
    const fs::path second = root / core::to_path("外部同步第二根");
    write_file(second / "before.cpp", "before\n");
    ui::Workspace workspace(ui::Theme{});
    workspace.set_metrics(8, 16, 20, 15);
    workspace.resize(1280, 860);
    workspace.open_folder(core::from_path(project));
    workspace.add_workspace_folder(core::from_path(second));
    visible(workspace, core::from_path(second.filename()));
    write_file(second / core::to_path("第二根新增.cpp"), "second\n");
    check(workspace.disk_tick() && visible(workspace, "第二根新增.cpp") &&
              visible(workspace, core::from_path(project.filename())) &&
              visible(workspace, core::from_path(second.filename())),
          "多根工作区外部同步保留两个真实根目录");
  }
}

void test_tree_file_operations(const fs::path& root) {
  const fs::path project = root / core::to_path("文件树操作");
  const fs::path source = project / core::to_path("原始.cpp");
  write_file(source, "keep\n");
  ui::Workspace workspace(ui::Theme{});
  workspace.set_metrics(8, 16, 20, 15);
  workspace.resize(1280, 860);
  workspace.open_folder(core::from_path(project));
  const auto click = [&](const std::string& label) {
    PositionPainter painter;
    workspace.draw(painter);
    for (auto it = painter.entries.rbegin(); it != painter.entries.rend(); ++it) {
      if (it->text != label) continue;
      workspace.mouse_down(it->x + 1,
                           it->baseline - painter.ascent() + painter.line_height() / 2, false);
      return true;
    }
    return false;
  };
  const auto right_file = [&](const std::string& label) {
    PositionPainter painter;
    workspace.draw(painter);
    for (const auto& entry : painter.entries) {
      if (entry.text != label || entry.x >= 288) continue;
      workspace.right_click(entry.x + 1,
                            entry.baseline - painter.ascent() + painter.line_height() / 2);
      return true;
    }
    return false;
  };
  ui::KeyEvent enter;
  enter.key = ui::Key::Enter;
  check(right_file("原始.cpp") && click("新建文件"), "文件树菜单打开新建文件输入框");
  workspace.text("新建.cpp");
  workspace.key(enter);
  const fs::path created = project / core::to_path("新建.cpp");
  check(fs::is_regular_file(created), "文件树可创建中文名称文件");
  workspace.text("preserve\n");
  save(workspace);
  check(right_file("新建.cpp") && click("新建文件"), "文件树可对已有名称再次执行新建");
  workspace.text("新建.cpp");
  workspace.key(enter);
  check(read_file(created) == "preserve\n", "新建同名文件不会清空已有内容");
  workspace.text("// dirty\n");
  workspace.toggle_breakpoint_at(1);
  check(right_file("新建.cpp") && click("重命名"), "文件树菜单打开重命名输入框");
  workspace.text("重命名.cpp");
  workspace.key(enter);
  const fs::path renamed = project / core::to_path("重命名.cpp");
  check(!fs::exists(created) && fs::is_regular_file(renamed), "文件树可重命名中文名称文件");
  check(workspace.title().find("重命名.cpp") != std::string::npos &&
            workspace.dap_points(core::from_path(created)).empty() &&
            workspace.dap_points(core::from_path(renamed)).size() == 1,
        "重命名同步活动标签和断点路径");
  save(workspace);
  check(!fs::exists(created) && read_file(renamed) == "preserve\n// dirty\n",
        "重命名后保存未保存内容且不会重建旧文件");
  check(right_file("重命名.cpp") && click("删除"), "文件树右键删除弹出居中完整路径确认框");
  {
    PositionPainter p;
    workspace.draw(p);
    std::string all;
    for (const auto& e : p.entries) all += e.text;
    check(all.find("重命名.cpp") != std::string::npos && all.find("取消") != std::string::npos &&
              all.find("永久删除") != std::string::npos,
          "删除确认框显示完整路径及取消/永久删除按钮");
  }
  {
    ui::KeyEvent esc;
    esc.key = ui::Key::Escape;
    workspace.key(esc);
  }
  check(fs::exists(renamed), "删除确认框按 Escape 取消不删除文件");
  check(right_file("重命名.cpp") && click("删除"), "再次打开删除确认框");
  {
    ui::KeyEvent ent;
    ent.key = ui::Key::Enter;
    workspace.key(ent);
  }
  check(!fs::exists(renamed), "文件树确认后可删除中文名称文件");

  // 注入 trash_path 时优先走回收站，不调用硬删 remove_tree。
  const fs::path trashed = project / core::to_path("回收站测试.cpp");
  write_file(trashed, "keep\n");
  std::string got_trash;
  bool hard_removed = false;
  workspace.trash_path = [&](const std::string& p) {
    got_trash = p;
    return true;
  };
  workspace.remove_tree = [&](const std::string&) {
    hard_removed = true;
    return true;
  };
  workspace.open_folder(core::from_path(project));
  check(right_file("回收站测试.cpp") && click("删除"), "注入回收站回调时打开删除确认框");
  {
    PositionPainter painter;
    workspace.draw(painter);
    bool clicked = false;
    for (auto it = painter.entries.rbegin(); it != painter.entries.rend(); ++it) {
      if (it->text != "移到回收站") continue;
      // 按钮文字居中绘制；PositionPainter 按 UTF-8 字节数估宽偏大，点中心才能稳落按钮内。
      workspace.mouse_down(it->x + painter.text_width(it->text) * 0.5,
                           it->baseline - painter.ascent() + painter.line_height() / 2, false);
      clicked = true;
      break;
    }
    check(clicked, "确认框显示并可点击移到回收站");
  }
  check(got_trash == core::from_path(trashed) && !hard_removed,
        "删除操作优先调用 trash_path 而不是硬删 remove_tree");
}

void test_tree_copy_paste(const fs::path& root) {
  const fs::path project = root / core::to_path("剪贴板操作");
  const fs::path source = project / core::to_path("中文.cpp");
  const fs::path target = project / core::to_path("目标");
  write_file(source, "clipboard\n");
  fs::create_directories(target);
  ui::Workspace workspace(ui::Theme{});
  workspace.set_metrics(8, 16, 20, 15);
  workspace.resize(1280, 860);
  workspace.open_folder(core::from_path(project));
  workspace.open_path(core::from_path(source));
  const auto click_tree = [&](const std::string& label) {
    PositionPainter painter;
    workspace.draw(painter);
    for (const auto& entry : painter.entries) {
      if (entry.text != label || entry.x >= 288) continue;
      workspace.mouse_down(entry.x + 1,
                           entry.baseline - painter.ascent() + painter.line_height() / 2, false);
      return true;
    }
    return false;
  };
  ui::KeyEvent copy;
  copy.ctrl = true;
  copy.code = 'c';
  ui::KeyEvent paste;
  paste.ctrl = true;
  paste.code = 'v';
  check(click_tree("中文.cpp"), "复制测试定位中文树节点");
  workspace.key(copy);
  workspace.key(paste);
  const fs::path copied = project / core::to_path("中文 copy.cpp");
  check(read_file(copied) == "clipboard\n", "文件树复制中文文件并保留内容");
  workspace.key(paste);
  const fs::path copied2 = project / core::to_path("中文 copy 2.cpp");
  check(read_file(copied2) == "clipboard\n", "重复粘贴递增副本名称");

  workspace.open_path(core::from_path(source));
  check(click_tree("中文.cpp"), "移动测试定位中文树节点");
  ui::KeyEvent cut;
  cut.ctrl = true;
  cut.code = 'x';
  workspace.key(cut);
  check(click_tree("目标"), "移动测试定位目标目录");
  workspace.key(paste);
  const fs::path moved = target / core::to_path("中文.cpp");
  check(!fs::exists(source) && read_file(moved) == "clipboard\n", "文件树移动中文文件到目录");
  ui::KeyEvent escape;
  escape.key = ui::Key::Escape;
  workspace.key(escape);
  ui::KeyEvent end;
  end.ctrl = true;
  end.key = ui::Key::End;
  workspace.key(end);
  workspace.text("// moved\n");
  save(workspace);
  check(!fs::exists(source) && read_file(moved) == "clipboard\n// moved\n",
        "移动已打开文件后保存使用新路径");
}

void test_tree_drag_move(const fs::path& root) {
  const fs::path project = root / core::to_path("拖拽移动");
  const fs::path source = project / core::to_path("源文件.cpp");
  const fs::path target = project / core::to_path("目标目录");
  write_file(source, "drag\n");
  fs::create_directories(target);
  ui::Workspace workspace(ui::Theme{});
  workspace.set_metrics(8, 16, 20, 15);
  workspace.resize(1280, 860);
  workspace.open_folder(core::from_path(project));
  workspace.open_path(core::from_path(source));
  const auto position = [&](const std::string& label, double& x, double& y) {
    PositionPainter painter;
    workspace.draw(painter);
    for (const auto& entry : painter.entries) {
      if (entry.text != label || entry.x >= 288) continue;
      x = entry.x + 1;
      y = entry.baseline - painter.ascent() + painter.line_height() / 2;
      return true;
    }
    return false;
  };
  double sx = 0, sy = 0, tx = 0, ty = 0;
  check(position("源文件.cpp", sx, sy) && position("目标目录", tx, ty),
        "拖拽测试定位源文件和目标目录");
  workspace.mouse_down(sx, sy, false);
  workspace.mouse_move(tx, ty);
  workspace.mouse_up(tx, ty);
  const fs::path moved = target / core::to_path("源文件.cpp");
  check(!fs::exists(source) && read_file(moved) == "drag\n", "文件树拖拽移动中文文件");
  ui::KeyEvent escape;
  escape.key = ui::Key::Escape;
  workspace.key(escape);
  ui::KeyEvent end;
  end.ctrl = true;
  end.key = ui::Key::End;
  workspace.key(end);
  workspace.text("// dragged\n");
  save(workspace);
  check(!fs::exists(source) && read_file(moved) == "drag\n// dragged\n",
        "拖拽移动已打开文件后保存使用新路径");

  // 回归：单击源目录并正常松手后，绝不能残留 tree_drag_path_ 导致后续点击/拖动误移源目录。
  const fs::path src_dir = project / core::to_path("母目录");
  const fs::path dst_dir = project / core::to_path("子目录");
  fs::create_directories(src_dir);
  fs::create_directories(dst_dir);
  workspace.open_folder(core::from_path(project));
  double ax = 0, ay = 0, bx = 0, by = 0;
  check(position("母目录", ax, ay) && position("子目录", bx, by), "幽灵拖拽测试定位双目录");
  workspace.mouse_down(ax, ay, false);
  workspace.mouse_up(ax, ay);  // 正常单击松手，未拖拽
  workspace.mouse_move(bx, by);
  workspace.mouse_up(bx, by);  // 模拟后续在另一目录上松手
  check(fs::is_directory(src_dir) && !fs::exists(dst_dir / core::to_path("母目录")),
        "单击目录松手后不残留幽灵拖拽源，不会把母目录误移进子目录");
}

void test_tree_directory_recursion_guard(const fs::path& root) {
  const fs::path project = root / "directory-recursion";
  const fs::path folder = project / "folder";
  const fs::path child_path = folder / "child";
  const fs::path alias = project / "alias";
  write_file(folder / "keep.txt", "keep\n");
  fs::create_directories(child_path);
  std::error_code ec;
  fs::create_directory_symlink(child_path, alias, ec);
  bool alias_ok = !ec && fs::is_directory(alias);
#ifdef _WIN32
  if (!alias_ok) {
    // Windows 的目录 junction 不需要符号链接权限，同样能验证真实路径别名。
    const std::string quoted_alias = core::shell::quote(core::from_path(alias));
    const std::string quoted_child = core::shell::quote(core::from_path(child_path));
    const auto linked = platform::exec("mklink /J " + quoted_alias + " " + quoted_child +
                                       std::string(core::shell::kMergeStderr));
    alias_ok = linked.code == 0 && fs::is_directory(alias);
  }
#endif
  if (!alias_ok) std::printf("SKIP 当前系统不允许创建目录链接\n");
  ui::Workspace workspace(ui::Theme{});
  workspace.set_metrics(8, 16, 20, 15);
  workspace.resize(1280, 860);
  workspace.open_folder(core::from_path(project));
  PositionPainter painter;
  workspace.draw(painter);
  const auto entry = std::find_if(painter.entries.begin(), painter.entries.end(), [](const auto& item) {
    return item.text == "folder" && item.x < 288;
  });
  check(entry != painter.entries.end(), "目录递归测试定位树节点");
  if (entry != painter.entries.end())
    workspace.mouse_down(entry->x + 1,
                         entry->baseline - painter.ascent() + painter.line_height() / 2, false);
  ui::KeyEvent copy;
  copy.ctrl = true;
  copy.code = 'c';
  workspace.key(copy);
  ui::KeyEvent paste;
  paste.ctrl = true;
  paste.code = 'v';
  workspace.key(paste);
  check(!fs::exists(folder / "folder") && read_file(folder / "keep.txt") == "keep\n",
        "目录粘贴到自身不会递归嵌套或改动原内容");
  PositionPainter child_painter;
  workspace.draw(child_painter);
  const auto child = std::find_if(child_painter.entries.begin(), child_painter.entries.end(),
                                  [](const auto& item) {
                                    return item.text == "child" && item.x < 288;
                                  });
  check(child != child_painter.entries.end(), "目录递归测试定位子目录");
  if (child != child_painter.entries.end())
    workspace.mouse_down(child->x + 1,
                         child->baseline - child_painter.ascent() + child_painter.line_height() / 2,
                         false);
  workspace.key(paste);
  check(!fs::exists(child_path / "folder") && read_file(folder / "keep.txt") == "keep\n",
        "目录粘贴到子目录同样被阻止");
  if (alias_ok) {
    PositionPainter alias_painter;
    workspace.draw(alias_painter);
    const auto link = std::find_if(alias_painter.entries.begin(), alias_painter.entries.end(),
                                   [](const auto& item) {
                                     return item.text == "alias" && item.x < 288;
                                   });
    check(link != alias_painter.entries.end(), "目录递归测试定位符号链接别名");
    if (link != alias_painter.entries.end())
      workspace.mouse_down(link->x + 1,
                           link->baseline - alias_painter.ascent() + alias_painter.line_height() / 2,
                           false);
    workspace.key(paste);
    check(!fs::exists(child_path / "folder") && !fs::exists(alias / "folder") &&
              read_file(folder / "keep.txt") == "keep\n",
          "目录粘贴到指向子目录的符号链接同样被阻止");

    const auto locate = [&workspace](const std::string& label, double& x, double& y) {
      PositionPainter positions;
      workspace.draw(positions);
      for (const auto& item : positions.entries) {
        if (item.text != label || item.x >= 288) continue;
        x = item.x + 1;
        y = item.baseline - positions.ascent() + positions.line_height() / 2;
        return true;
      }
      return false;
    };
    double sx = 0, sy = 0, tx = 0, ty = 0;
    const bool source_found = locate("folder", sx, sy);
    if (source_found) workspace.mouse_down(sx, sy, false);
    const bool target_found = locate("alias", tx, ty);
    if (source_found && target_found) {
      workspace.mouse_move(tx, ty);
      workspace.mouse_up(tx, ty);
    }
    check(source_found && target_found && fs::is_directory(folder) &&
              !fs::exists(child_path / "folder") && read_file(folder / "keep.txt") == "keep\n",
          "拖拽目录到其子目录的链接别名同样被阻止");
  }
}

void test_dropped_folder_rules(const fs::path& root) {
  const fs::path folder = root / "dropped-folder";
  const fs::path file = folder / "inside.cpp";
  write_file(file, "int main() {}\n");
  ui::Workspace workspace(ui::Theme{});
  workspace.resize(1280, 860);
  workspace.open_dropped_path(core::from_path(folder), true);
  std::error_code ec;
  check(!workspace.last_workspace().empty() &&
            fs::equivalent(core::to_path(workspace.last_workspace()), folder, ec) && !ec,
        "单独拖入目录可打开工作区");
  workspace.open_dropped_path(core::from_path(file), false);
  check(workspace.title().find("inside.cpp") != std::string::npos,
        "混合拖放中的文件正常打开");
  workspace.open_dropped_path(core::from_path(folder), false);
  ToastPainter painter;
  workspace.draw(painter);
  check(workspace.title().find("inside.cpp") != std::string::npos &&
            std::any_of(painter.texts.begin(), painter.texts.end(), [](const std::string& text) {
              return text.find("目录请单独拖入") != std::string::npos;
            }),
        "混合拖放目录不会清除当前文件标签");
}

void test_welcome_button_clicks(const fs::path& root) {
  const fs::path file = root / "welcome-file.cpp";
  const fs::path folder = root / "welcome-folder";
  write_file(file, "int main() {}\n");
  fs::create_directories(folder);
  ui::Workspace workspace(ui::Theme{});
  workspace.resize(1280, 860);
  bool open_called = false;
  bool folder_called = false;
  workspace.pick_file = [&](const std::string&) {
    open_called = true;
    return file.string();
  };
  workspace.pick_folder = [&](const std::string&) {
    folder_called = true;
    return folder.string();
  };
  const auto click = [&](const std::string& label) {
    PositionPainter painter;
    workspace.draw(painter);
    for (const auto& entry : painter.entries) {
      if (entry.text != label) continue;
      workspace.mouse_down(entry.x,
                           entry.baseline - painter.ascent() + painter.line_height() / 2, false);
      return true;
    }
    return false;
  };
  check(click("新建文件") && workspace.title().find("未命名") != std::string::npos,
        "欢迎屏新建文件按钮执行正确命令");
  ui::KeyEvent close;
  close.ctrl = true;
  close.code = 'w';
  workspace.key(close);
  check(click("打开文件…") && open_called && workspace.title().find("welcome-file.cpp") != std::string::npos,
        "欢迎屏打开文件按钮调用原生选择器");
  workspace.key(close);
  check(click("打开文件夹…") && folder_called &&
            workspace.last_workspace().find("welcome-folder") != std::string::npos,
        "欢迎屏打开文件夹按钮调用原生选择器");
  check(click("显示所有命令…"), "欢迎屏命令按钮命中");
  PositionPainter commands;
  workspace.draw(commands);
  check(std::any_of(commands.entries.begin(), commands.entries.end(), [](const auto& entry) {
          return entry.text == "命令";
        }),
        "欢迎屏命令按钮打开命令面板");
  ui::KeyEvent escape;
  escape.key = ui::Key::Escape;
  workspace.key(escape);
  check(click("welcome-file.cpp") && workspace.title().find("welcome-file.cpp") != std::string::npos,
        "欢迎屏最近文件按钮打开对应文件");
}

void test_output_debug_tabs_and_console(const fs::path& root) {
  const fs::path project = root / "debug-output-tabs";
  const fs::path source = project / "main.cpp";
  const fs::path target = project / "app";
  write_file(source, "int main() { return 0; }\n");
  write_file(target, "placeholder\n");
  std::error_code tec;
  fs::last_write_time(target, fs::last_write_time(source) + std::chrono::seconds(2), tec);
  write_file(project / ".quanta" / "launch.json", R"JSON({
    "configurations": [{
      "name": "C++: app (Debug)",
      "type": "cppdbg",
      "program": "${workspaceFolder}/app"
    }]
  })JSON");
  core::DapClient dap;
  auto tr = std::make_unique<ScriptedTransport>();
  ScriptedTransport* transport = tr.get();
  dap.attach(std::move(tr));
  ui::Workspace ws(ui::Theme{});
  ws.set_metrics(8, 16, 20, 15);
  ws.resize(1280, 860);
  ws.set_dap_client(&dap);
  ws.open_path(source.string());
  dap.on_output_category = [&](const std::string& text, const std::string& category) {
    ws.debug_output(text, category);
  };
  dap.on_log = [&](const std::string& text) { ws.debug_log(text); };
  dap.on_evaluate = [&](const std::string& value) { ws.debug_show_value(value); };
  ui::KeyEvent f5;
  f5.key = ui::Key::F5;
  ws.key(f5);
  check(ws.debugging(), "输出/调试分栏测试：调试会话启动");
  const auto click_tab = [&](const std::string& label) {
    PositionPainter p;
    ws.draw(p);
    for (const auto& e : p.entries) {
      if (e.text != label || e.baseline < 300) continue;
      ws.mouse_down(e.x + 1, e.baseline - 5, false);
      return true;
    }
    return false;
  };
  const auto shown = [&](const std::string& needle) {
    PositionPainter p;
    ws.draw(p);
    return painter_has_text(p, needle);
  };

  // 底部固定标签新增“调试”，调试记录进“调试”，不再污染“输出”。
  {
    PositionPainter tabs;
    ws.draw(tabs);
    check(painter_has_exact(tabs, "终端") && painter_has_exact(tabs, "输出") &&
              painter_has_exact(tabs, "调试") && painter_has_exact(tabs, "问题") &&
              painter_has_exact(tabs, "端口"),
          "底部标签栏包含 终端/输出/调试/问题/端口");
  }
  ws.debug_on_stopped("breakpoint");
  core::DapFrame frame;
  frame.id = 1;
  frame.name = "main";
  frame.path = core::from_path(source);
  frame.line = 1;
  ws.debug_on_stack({frame});
  check(shown("[停住: breakpoint]") && shown("栈顶 main"),
        "停住原因与栈顶写入“调试”页");
  check(click_tab("输出"), "点击底部“输出”标签");
  PositionPainter out_initial;
  ws.draw(out_initial);
  check(!painter_has_text(out_initial, "[停住: breakpoint]") &&
            !painter_has_text(out_initial, "栈顶 main"),
        "“输出”页不显示停住原因/栈顶等调试记录");

  // DAP output 分类：stdout/stderr 进“输出”，console/important 进“调试”。
  transport->incoming +=
      dap_frame(dap_event("output", R"({"category":"stdout","output":"PROGRAM_SCREEN_OUT\n"})"));
  dap.pump();
  check(shown("PROGRAM_SCREEN_OUT") && !shown("栈顶 main"),
        "程序 stdout 事件显示在“输出”页，不混入调试记录");
  transport->incoming +=
      dap_frame(dap_event("output", R"({"category":"console","output":"GDB_CONSOLE_NOTE\n"})"));
  dap.pump();
  check(!shown("GDB_CONSOLE_NOTE"), "非程序输出事件不写入当前“输出”页");
  check(click_tab("调试"), "点击底部“调试”标签");
  check(shown("GDB_CONSOLE_NOTE") && shown("[停住: breakpoint]") &&
            !shown("PROGRAM_SCREEN_OUT"),
        "“调试”页展示调试记录且不混入程序 stdout");
  check(ws.debug_console_focused(), "点击“调试”标签后焦点进入调试控制台输入行");

  // 调试控制台：输入 gdb 指令走 evaluate(context=repl)，结果显示回“调试”页。
  ws.text("info locals");
  check(shown("> info locals"), "调试控制台输入行显示待执行命令");
  ui::KeyEvent enter;
  enter.key = ui::Key::Enter;
  ws.key(enter);
  {
    const auto reqs = dap_requests(transport->outgoing);
    const ScriptedDapRequest* ev = last_dap_request(reqs, "evaluate");
    const core::Json* expr = ev ? ev->arguments.find("expression") : nullptr;
    const core::Json* context = ev ? ev->arguments.find("context") : nullptr;
    check(ev && expr && expr->is_string() && expr->str() == "info locals" && context &&
              context->is_string() && context->str() == "repl",
          "调试控制台回车发送 evaluate(context=repl) 的 gdb 指令");
    if (ev) {
      transport->incoming +=
          dap_frame(dap_response(ev->seq, "evaluate", R"({"result":"x = 42"})"));
      dap.pump();
    }
  }
  check(shown("> info locals") && shown("x = 42"),
        "gdb 指令回显与结果显示在“调试”页");

  // 失败响应写入“调试”页，不进入“输出”。
  ws.text("badcmd");
  ws.key(enter);
  {
    const auto reqs = dap_requests(transport->outgoing);
    const ScriptedDapRequest* ev = last_dap_request(reqs, "evaluate");
    if (ev) {
      const std::string fail =
          "{\"seq\":3,\"type\":\"response\",\"request_seq\":" + std::to_string(ev->seq) +
          ",\"command\":\"evaluate\",\"success\":false,"
          "\"message\":\"Undefined command: badcmd\"}";
      transport->incoming += dap_frame(fail);
      dap.pump();
    }
  }
  check(shown("evaluate 失败") && shown("Undefined command"),
        "调试控制台错误显示在“调试”页");
  check(click_tab("输出"), "切回“输出”页检查隔离");
  check(shown("PROGRAM_SCREEN_OUT") && !shown("evaluate 失败") &&
            !shown("> info locals"),
        "“输出”页只保留程序屏幕输出，不包含调试控制台内容");

  // 历史命令与 Esc 退回编辑器。
  check(click_tab("调试") && ws.debug_console_focused(), "再次进入调试控制台");
  ui::KeyEvent up;
  up.key = ui::Key::Up;
  ws.key(up);
  check(shown("> badcmd"), "调试控制台 ↑ 调出上一条 gdb 指令");
  ui::KeyEvent esc;
  esc.key = ui::Key::Escape;
  ws.key(esc);
  check(ws.focus_area() == ui::Workspace::FocusArea::Editor,
        "调试控制台 Esc 把焦点交回编辑器");
  dap.stop();
}

void test_ipython_completion_popup(const fs::path& root) {
  const fs::path project = root / "ipy-complete-popup";
  write_file(project / "main.py", "value = 1\n");
  PositionPainter base;
  ui::Workspace ws(ui::Theme{});
  ws.set_metrics(base.advance(), 16.0, base.line_height(), base.ascent());
  ws.resize(1280, 860);
  ws.tool_checker = [](const std::string& cmd) {
    return cmd.find(" -m IPython") != std::string::npos || cmd == "ipython";
  };
  ws.open_folder(core::from_path(project));
  ws.open_path(core::from_path(project / "main.py"));
  ui::KeyEvent toggle;
  toggle.ctrl = true;
  toggle.shift = true;
  toggle.code = 'x';
  ws.key(toggle);
  check(ws.ipython_panel_visible(), "IPython 补全：打开右侧面板");
  std::string launch_dir;
  std::string launch_input;
  check(ws.ipython_wants_start(launch_dir, launch_input) &&
            launch_input.find("-m IPython") != std::string::npos,
        "IPython 补全：消费启动输入");
  ws.ipython_set_running(true);
  check(!ws.ipython_bridge_dir().empty(), "IPython 补全：桥接目录可用");
  const fs::path bridge = core::to_path(ws.ipython_bridge_dir());
  ws.ipython_feed("\x1b[2J\x1b[HIn [1]: va");
  ws.set_focus(ui::Workspace::FocusArea::Ipython);
  ws.text("l");
  ws.ipython_feed("l");
  std::this_thread::sleep_for(std::chrono::milliseconds(230));
  ws.lsp_tick();
  std::string typed;
  check(ws.ipython_take_input(typed) && typed == "l", "IPython 补全：输入字符已发往终端");
  const fs::path req_path = bridge / "complete_request.json";
  check(fs::exists(req_path), "IPython 补全：输入停顿后写入补全请求");
  int id = -1;
  {
    const std::string body = read_file(req_path);
    std::string err;
    const core::Json req = core::Json::parse(body, &err);
    const core::Json* id_j = req.find("id");
    const core::Json* code_j = req.find("code");
    const core::Json* pos_j = req.find("cursor_pos");
    if (err.empty() && id_j && id_j->is_number()) id = static_cast<int>(id_j->number());
    check(err.empty() && id >= 0 && code_j && code_j->is_string() && code_j->str() == "val" &&
              pos_j && pos_j->is_number() && static_cast<int>(pos_j->number()) == 3,
          "IPython 补全：请求携带当前输入行与光标位置");
  }
  check(id >= 0, "IPython 补全：请求带唯一 id");
  {
    core::Json resp = core::Json::object();
    resp.set("id", core::Json(static_cast<double>(id)));
    resp.set("start", core::Json(0));
    resp.set("end", core::Json(3));
    core::Json matches = core::Json::array();
    matches.push(core::Json("value"));
    matches.push(core::Json("value_extra"));
    resp.set("matches", std::move(matches));
    write_file(bridge / "complete_response.json", resp.dump());
  }
  ws.lsp_tick();
  PositionPainter popup;
  ws.draw(popup);
  check(painter_has_exact(popup, "value") && painter_has_exact(popup, "value_extra"),
        "IPython 补全：回包后弹出候选列表");
  ui::KeyEvent down;
  down.key = ui::Key::Down;
  ws.key(down);
  ui::KeyEvent tab;
  tab.key = ui::Key::Tab;
  ws.key(tab);
  std::string applied;
  check(ws.ipython_take_input(applied) &&
            applied == std::string(3, '\x7f') + "value_extra",
        "IPython 补全：Tab 接受选中项并用退格替换当前前缀");
  PositionPainter closed;
  ws.draw(closed);
  check(!painter_has_exact(closed, "value_extra"), "IPython 补全：接受后关闭弹窗");

  // 手动 Tab：没有候选时也请求一次；这里验证 Esc 关闭候选、不退出控制台。
  ws.ipython_feed("\x1b[2J\x1b[HIn [1]: os.p");
  ws.set_focus(ui::Workspace::FocusArea::Editor);
  ws.set_focus(ui::Workspace::FocusArea::Ipython);
  ws.key(tab);
  ws.lsp_tick();
  int id2 = -1;
  if (fs::exists(req_path)) {
    const core::Json req = core::Json::parse(read_file(req_path), nullptr);
    if (const core::Json* j = req.find("id"); j && j->is_number())
      id2 = static_cast<int>(j->number());
  }
  if (id2 >= 0) {
    core::Json resp = core::Json::object();
    resp.set("id", core::Json(static_cast<double>(id2)));
    resp.set("start", core::Json(0));
    resp.set("end", core::Json(5));
    core::Json matches = core::Json::array();
    matches.push(core::Json("os.path"));
    resp.set("matches", std::move(matches));
    write_file(bridge / "complete_response.json", resp.dump());
    ws.lsp_tick();
    PositionPainter p2;
    ws.draw(p2);
    check(painter_has_exact(p2, "os.path"), "IPython 补全：手动 Tab 请求补全并弹出 os.path");
    ui::KeyEvent esc;
    esc.key = ui::Key::Escape;
    ws.key(esc);
    PositionPainter p3;
    ws.draw(p3);
    check(!painter_has_exact(p3, "os.path") &&
              ws.focus_area() == ui::Workspace::FocusArea::Ipython,
          "IPython 补全：Esc 只关闭候选弹窗，仍留在控制台");
  } else {
    check(false, "IPython 补全：手动 Tab 写入请求");
  }
}

void test_debug_keeps_program_output_visible(const fs::path& root) {
  const fs::path source = root / "debug-output-keep.cpp";
  write_file(source, "int main() { return 0; }\n");
  ui::Workspace ws(ui::Theme{});
  ws.set_metrics(8, 16, 20, 15);
  ws.resize(1280, 860);
  ws.open_path(source.string());
  ws.debug_output("DEBUG_PROGRAM_SOUT\n", "stdout");
  ws.debug_on_terminated();
  PositionPainter p;
  ws.draw(p);
  check(painter_has_text(p, "DEBUG_PROGRAM_SOUT") && painter_has_exact(p, "输出") &&
            !painter_has_text(p, "[调试会话结束]"),
        "调试程序有 stdout 时结束后保留“输出”页可见");
  // 单步停住时用户正看着「输出」，不能强制切回「调试」。
  {
    ui::Workspace ws2(ui::Theme{});
    ws2.set_metrics(8, 16, 20, 15);
    ws2.resize(1280, 860);
    ws2.open_path(source.string());
    ws2.debug_output("STEP_OUTPUT_LINE\n", "stdout");
    ws2.debug_on_stopped("step");
    PositionPainter p2;
    ws2.draw(p2);
    check(painter_has_text(p2, "STEP_OUTPUT_LINE") &&
              !painter_has_text(p2, "[停住: step]"),
          "单步停住保留正在查看的输出页不跳回调试");
  }
  {
    ui::Workspace ws3(ui::Theme{});
    ws3.set_metrics(8, 16, 20, 15);
    ws3.resize(1280, 860);
    ws3.open_path(source.string());
    ws3.debug_on_stopped("step");
    PositionPainter p3;
    ws3.draw(p3);
    check(painter_has_text(p3, "[停住: step]"),
          "未查看输出页时单步停住仍在调试页显示记录");
  }
}

void test_output_selection_copy(const fs::path& root) {
  const fs::path source = root / "output-copy.cpp";
  write_file(source, "int main() { return 0; }\n");
  MemoryClipboard clipboard;
  ui::Workspace ws(ui::Theme{});
  ws.set_metrics(8, 16, 20, 15);
  ws.resize(1280, 860);
  ws.open_path(source.string());
  ws.set_clipboard(&clipboard);
  ws.debug_output("COPYME alpha beta\nSECOND line\n");
  const auto entry_for = [&](const std::string& text, PositionPainter& painter)
      -> const PositionPainter::Entry* {
    for (const auto& e : painter.entries)
      if (e.text == text) return &e;
    return nullptr;
  };
  PositionPainter p;
  ws.draw(p);
  const auto* e = entry_for("COPYME alpha beta", p);
  check(e != nullptr, "输出面板绘制程序输出文本");
  if (e) {
    const double y = e->baseline - p.ascent() + p.line_height() / 2;
    ws.mouse_down(e->x + 1, y, false);
    ws.mouse_move(e->x + p.text_width("COPYME") + 1, y);
    ws.mouse_up(e->x + p.text_width("COPYME") + 1, y);
    ui::KeyEvent copy;
    copy.ctrl = true;
    copy.code = 'c';
    ws.key(copy);
    check(clipboard.value == "COPYME", "输出面板拖选后 Ctrl+C 复制选区文本");
  }
  // 右键输出面板也能复制当前选区。
  clipboard.value.clear();
  ws.debug_output("RIGHTCLICK copy\n");
  PositionPainter p2;
  ws.draw(p2);
  const auto* e2 = entry_for("RIGHTCLICK copy", p2);
  if (e2) {
    const double y = e2->baseline - p2.ascent() + p2.line_height() / 2;
    ws.mouse_down(e2->x + 1, y, false);
    ws.mouse_move(e2->x + p2.text_width("RIGHTCLICK") + 1, y);
    ws.mouse_up(e2->x + p2.text_width("RIGHTCLICK") + 1, y);
    ws.right_click(e2->x + 4, y);
    PositionPainter menu;
    ws.draw(menu);
    bool clicked = false;
    for (const auto& m : menu.entries) {
      if (m.text != "复制") continue;
      ws.mouse_down(m.x + 2, m.baseline - menu.ascent() + menu.line_height() / 2, false);
      clicked = true;
      break;
    }
    check(clicked && clipboard.value == "RIGHTCLICK", "输出面板右键可复制当前选区");
  }
}

void test_breakpoint_context_delete(const fs::path& root) {
  const fs::path folder = root / "bp-context-project";
  const fs::path source = folder / "bp-context.cpp";
  write_file(source, "int main() {\n  int a = 1;\n  return a;\n}\n");
  ui::Workspace ws(ui::Theme{});
  ws.set_metrics(8, 16, 20, 15);
  ws.resize(1280, 860);
  ws.open_folder(folder.string());
  ws.open_path(source.string());
  ws.toggle_breakpoint_at(2);
  ws.toggle_breakpoint_at(3);
  const auto click = [&](const std::string& label) {
    PositionPainter painter;
    ws.draw(painter);
    for (const auto& e : painter.entries) {
      if (e.text != label) continue;
      ws.mouse_down(e.x + 1, e.baseline - painter.ascent() + painter.line_height() / 2, false);
      return true;
    }
    return false;
  };
  const auto shown = [&](const std::string& needle) {
    PositionPainter painter;
    ws.draw(painter);
    return std::any_of(painter.entries.begin(), painter.entries.end(),
                       [&](const auto& e) { return e.text.find(needle) != std::string::npos; });
  };
  check(click("\uf1dc") && shown("bp-context.cpp:2") && shown("bp-context.cpp:3"),
        "运行和调试侧栏列出两个断点");
  // 右键第一个断点删除。
  {
    PositionPainter painter;
    ws.draw(painter);
    for (const auto& e : painter.entries) {
      if (e.text.find("bp-context.cpp:2") == std::string::npos) continue;
      ws.right_click(e.x + 4, e.baseline - painter.ascent() + painter.line_height() / 2);
      break;
    }
  }
  check(shown("删除断点") && shown("删除所有断点"), "断点右键菜单提供删除断点与删除所有断点");
  check(click("删除断点") && !shown("bp-context.cpp:2") && shown("bp-context.cpp:3"),
        "右键删除单个断点后另一个断点保留");
  // 右键剩下的断点批量删除。
  {
    PositionPainter painter;
    ws.draw(painter);
    for (const auto& e : painter.entries) {
      if (e.text.find("bp-context.cpp:3") == std::string::npos) continue;
      ws.right_click(e.x + 4, e.baseline - painter.ascent() + painter.line_height() / 2);
      break;
    }
  }
  check(click("删除所有断点") && !shown("bp-context.cpp:3") && !shown("bp-context.cpp:2"),
        "断点右键可批量删除所有断点");
}

void test_activity_and_bottom_button_clicks(const fs::path& root) {
  const fs::path folder = root / "ui-buttons";
  fs::create_directories(folder);
  ui::Workspace workspace(ui::Theme{});
  workspace.resize(1280, 860);
  workspace.open_folder(folder.string());
  const auto click = [&](const std::string& label) {
    PositionPainter painter;
    workspace.draw(painter);
    for (const auto& entry : painter.entries) {
      if (entry.text != label) continue;
      workspace.mouse_down(entry.x + 1,
                           entry.baseline - painter.ascent() + painter.line_height() / 2, false);
      return true;
    }
    return false;
  };
  const auto shown = [&](std::string_view needle) {
    PositionPainter painter;
    workspace.draw(painter);
    return std::any_of(painter.entries.begin(), painter.entries.end(), [&](const auto& entry) {
      return entry.text.find(needle) != std::string::npos;
    });
  };
  check(click("\uf52a") && shown("输入关键字后回车") && !shown("ui-buttons"),
        "活动栏搜索图标打开搜索视图且隐藏文件树不重叠");
  check(click("\uf52a") && !shown("输入关键字后回车") && !shown("ui-buttons"),
        "再次点击当前搜索图标像 VS Code 一样收起侧边栏");
  check(click("\uf52a") && shown("输入关键字后回车"), "再次点击活动栏图标重新展开对应侧栏视图");
  check(click("\uf69d") && shown("暂存 0 · 更改 0") && !shown("输入关键字后回车"),
        "活动栏图标打开源代码管理");
  check(click("\uf1dc") && shown("调用栈") && !shown("暂存 0 · 更改 0"), "活动栏图标打开运行和调试");
  check(click("\uf3e5") && shown("自动保存"), "活动栏齿轮打开设置页");
  ui::KeyEvent escape;
  escape.key = ui::Key::Escape;
  workspace.key(escape);
  check(click("\uf3d8") && shown("ui-buttons"), "活动栏资源管理器恢复文件树");
  ui::KeyEvent ctrl_b;
  ctrl_b.ctrl = true;
  ctrl_b.code = 'b';
  workspace.key(ctrl_b);
  check(!shown("ui-buttons"), "Ctrl+B 可收起资源管理器");
  workspace.key(ctrl_b);
  check(shown("ui-buttons"), "Ctrl+B 再次按可恢复资源管理器");

  ui::KeyEvent terminal;
  terminal.ctrl = true;
  terminal.code = '`';
  workspace.key(terminal);
  check(click("输出"), "底部输出标签可点击");
  workspace.debug_output("OUTPUT_PANEL_MARKER\n");
  check(shown("OUTPUT_PANEL_MARKER"), "底部输出标签显示输出面板");
  check(click("问题") && shown("筛选…"), "底部问题标签显示问题筛选");
  check(click("端口") && shown("没有监听中的端口"), "底部端口标签显示端口面板");
  check(click("终端") && !shown("OUTPUT_PANEL_MARKER"), "底部终端标签切回终端");
}

void test_status_bar_menus(const fs::path& root) {
  const fs::path source = root / "status-menu.cpp";
  write_file(source, "int main() {}\n");
  ui::Workspace workspace(ui::Theme{});
  workspace.set_metrics(8, 16, 20, 15);
  workspace.resize(1280, 860);
  workspace.open_path(source.string());
  const auto click = [&](const std::string& label) {
    PositionPainter painter;
    workspace.draw(painter);
    for (const auto& entry : painter.entries) {
      if (entry.text != label) continue;
      workspace.mouse_down(entry.x + 1,
                           entry.baseline - painter.ascent() + painter.line_height() / 2, false);
      return true;
    }
    return false;
  };
  const auto click_segment = [&](const std::string& line, const std::string& segment) {
    PositionPainter painter;
    workspace.draw(painter);
    for (const auto& entry : painter.entries) {
      if (entry.text != line) continue;
      const size_t at = entry.text.find(segment);
      if (at == std::string::npos) return false;
      const double x = entry.x + painter.text_width(entry.text.substr(0, at)) +
                       painter.text_width(segment) / 2;
      workspace.mouse_down(x, entry.baseline - painter.ascent() + painter.line_height() / 2,
                           false);
      return true;
    }
    return false;
  };
  const auto shown = [&](std::string_view needle) {
    PositionPainter painter;
    workspace.draw(painter);
    return std::any_of(painter.entries.begin(), painter.entries.end(), [&](const auto& entry) {
      return entry.text.find(needle) != std::string::npos;
    });
  };
  check(click("Ln 1, Col 1") && shown("跳转到行"), "状态栏行列打开转到行");
  workspace.text("1");
  ui::KeyEvent enter;
  enter.key = ui::Key::Enter;
  workspace.key(enter);

  check(click("Spaces: 4") && shown("缩进 2 个空格"), "状态栏缩进打开宽度菜单");
  check(click("缩进 2 个空格") && shown("Spaces: 2"), "选择缩进宽度后状态实际更新");
  check(click_segment("UTF-8    LF    C++", "UTF-8") && shown("保留 UTF-8 BOM"),
        "UTF-8 编码菜单提供保留 BOM 操作");
  check(click("保留 UTF-8 BOM") && shown("UTF-8 BOM    LF    C++"),
        "编码菜单切换后状态栏立即显示 UTF-8 BOM");
  save(workspace);
  check(read_file(source).starts_with("\xEF\xBB\xBF"),
        "编码菜单添加 BOM 后保存实际写入 BOM");
  check(click_segment("UTF-8 BOM    LF    C++", "UTF-8") && shown("GBK（GB18030）"),
        "状态栏编码段打开编码菜单");
  check(click("GBK（GB18030）") && shown("GBK    LF    C++"),
        "选择 GBK 后状态实际更新");
  check(click_segment("GBK    LF    C++", "LF") && shown("CRLF（\\r\\n）"),
        "状态栏行尾段打开行尾菜单");
  check(click("CRLF（\\r\\n）") && shown("GBK    CRLF    C++"),
        "选择 CRLF 后状态实际更新");
  check(click_segment("GBK    CRLF    C++", "C++") && shown("Python"),
        "状态栏语言段打开语言菜单");
  check(click("Python") && shown("GBK    CRLF    Python"),
        "选择语言模式后状态实际更新");
}

void test_status_bar_python_and_bold_cmake(const fs::path& root) {
  // 右下角 Python 解释器：显示当前路径，点击选择同步 .quanta/launch.json，运行实际使用它。
  const fs::path py_project = root / "python-status-bar";
  write_file(py_project / "main.py", "print('ok')\n");
  write_file(py_project / ".venv" / "bin" / "python", "placeholder");
  const std::string venv_py =
      core::from_path(fs::absolute(py_project / ".venv" / "bin" / "python").lexically_normal());
  const std::string external_py = "external-python3";
  RecordingProcessHost process;
  ui::Workspace ws(ui::Theme{});
  ws.set_metrics(8, 16, 20, 15);
  ws.resize(1280, 860);
  ws.set_process_host(&process);
  ws.open_folder(py_project.string());
  ws.open_path((py_project / "main.py").string());
  const auto status_entry = [&](PositionPainter& painter, const std::string& needle) {
    for (const auto& e : painter.entries) {
      if (e.baseline > 820 && e.text.find(needle) != std::string::npos) return e;
    }
    return PositionPainter::Entry{};
  };
  const auto click_entry = [&](const PositionPainter::Entry& e) {
    if (e.text.empty()) return false;
    ws.mouse_down(e.x + 1, e.baseline - 17 + 10, false);
    return true;
  };
  const auto click_label = [&](const std::string& label) {
    PositionPainter painter;
    ws.draw(painter);
    for (const auto& e : painter.entries) {
      if (e.text == label) {
        ws.mouse_down(e.x + 1, e.baseline - 17 + 10, false);
        return true;
      }
    }
    return false;
  };

  PositionPainter initial;
  ws.draw(initial);
  const auto py_entry = status_entry(initial, ".venv");
  check(!py_entry.text.empty() && painter_has_exact(initial, "Ln 1, Col 1") &&
            painter_has_exact(initial, "UTF-8    LF    Python") &&
            painter_has_exact(initial, "Spaces: 4"),
        "右下角显示 Python 默认解释器路径且不挤掉行列/编码/EOL/语言");
  check(click_entry(py_entry), "点击 Python 解释器段打开菜单");
  PositionPainter py_menu;
  ws.draw(py_menu);
  check(painter_has_exact(py_menu, venv_py) &&
            painter_has_exact(py_menu, "输入解释器路径…") &&
            painter_has_exact(py_menu, "恢复自动发现"),
        "Python 解释器菜单列出候选路径、手动输入与恢复自动发现");
  check(click_label(venv_py), "点击菜单项选择 .venv 解释器");
  {
    const core::LaunchLoadResult doc = core::load_launch_config(py_project.string());
    check(doc.ok && doc.python_interpreter == venv_py &&
              read_file(py_project / ".quanta" / "launch.json").find("\"pythonInterpreter\"") !=
                  std::string::npos,
          "选择解释器写回 .quanta/launch.json 顶层 pythonInterpreter");
  }
  PositionPainter after_pick;
  ws.draw(after_pick);
  check(!status_entry(after_pick, ".venv").text.empty(),
        "选择解释器后状态栏立即显示新路径");
  {
    ui::KeyEvent run;
    run.ctrl = true;
    run.key = ui::Key::F5;
    ws.key(run);
    check(process.commands.size() == 1 &&
              process.commands.front().find(venv_py) != std::string::npos,
          "Python 运行实际使用 launch.json 指定的默认解释器");
    process.alive = false;
    process.exit_code = 0;
    ws.poll_process();
  }

  // JSON -> 状态栏：手工改顶层 pythonInterpreter 后重绘更新；清除后恢复自动发现。
  write_file(py_project / ".quanta" / "launch.json",
             "{\n  \"version\": \"0.2.0\",\n  \"pythonInterpreter\": \"" + external_py +
                 "\",\n  \"configurations\": []\n}\n");
  PositionPainter external;
  ws.draw(external);
  check(!status_entry(external, external_py).text.empty(),
        "手工修改 launch.json 后状态栏同步显示新 Python 解释器");
  const auto changed = status_entry(external, external_py);
  check(click_entry(changed) && click_label("恢复自动发现"), "Python 菜单可恢复自动发现");
  {
    const core::LaunchLoadResult doc = core::load_launch_config(py_project.string());
    check(doc.ok && doc.python_interpreter.empty() &&
              read_file(py_project / ".quanta" / "launch.json").find("pythonInterpreter") ==
                  std::string::npos,
          "恢复自动发现移除顶层 pythonInterpreter");
  }

  // CMakeLists 加粗：默认构建工程 / 多工程切换后跟随状态栏所选项目。
  const fs::path cmake_project = root / "bold-cmake";
  write_file(cmake_project / "CMakeLists.txt",
             "cmake_minimum_required(VERSION 3.16)\nproject(bold-cmake)\n"
             "add_executable(rootapp main.cpp)\n");
  write_file(cmake_project / "main.cpp", "int main() { return 0; }\n");
  write_file(cmake_project / "sub" / "CMakeLists.txt",
             "cmake_minimum_required(VERSION 3.16)\nproject(sub)\n"
             "add_executable(subapp main.cpp)\n");
  write_file(cmake_project / "sub" / "main.cpp", "int main() { return 0; }\n");
  write_file(cmake_project / ".quanta" / "launch.json", R"JSON({
    "configurations": [
      {"name": "C++: rootapp (Debug)", "type": "cppdbg",
       "program": "${command:cmake.launchTargetPath}",
       "cmakeLists": "${workspaceFolder}/CMakeLists.txt",
       "buildDirectory": "${workspaceFolder}/build",
       "target": "rootapp", "buildTarget": "ALL", "buildType": "Debug"},
      {"name": "C++: subapp (Debug)", "type": "cppdbg",
       "program": "${command:cmake.launchTargetPath}",
       "cmakeLists": "${workspaceFolder}/sub/CMakeLists.txt",
       "buildDirectory": "${workspaceFolder}/sub/build",
       "target": "subapp", "buildTarget": "ALL", "buildType": "Debug"}
    ]
  })JSON");
  {
    core::Json settings = core::Json::object();
    core::Json expanded = core::Json::array();
    expanded.push(core::Json(core::from_path(fs::absolute(cmake_project / "sub"))));
    settings.set("expanded", std::move(expanded));
    write_file(cmake_project / ".quanta" / "settings.json", settings.dump());
  }
  ui::Workspace cm(ui::Theme{});
  cm.set_metrics(8, 16, 20, 15);
  cm.resize(1440, 860);
  cm.open_folder(cmake_project.string());
  cm.open_path((cmake_project / "main.cpp").string());
  const auto cmake_entries = [&](PositionPainter& painter) {
    std::vector<PositionPainter::Entry> out;
    for (const auto& e : painter.entries)
      if (e.text == "CMakeLists.txt") out.push_back(e);
    std::sort(out.begin(), out.end(),
              [](const auto& a, const auto& b) { return a.baseline < b.baseline; });
    return out;
  };
  PositionPainter bold_view;
  cm.draw(bold_view);
  auto cmake_rows = cmake_entries(bold_view);
  // 展开的 sub 目录排在 root 文件前：较小 baseline 是 sub/CMakeLists.txt。
  check(cmake_rows.size() == 2 && !cmake_rows[0].bold && cmake_rows[1].bold,
        "默认构建工程的 CMakeLists.txt 在文件树中加粗黑体");
  // 状态栏切到 sub 工程后，sub/CMakeLists.txt 变为加粗，root 取消加粗。
  PositionPainter cm_view;
  cm.draw(cm_view);
  PositionPainter::Entry project_entry;
  for (const auto& e : cm_view.entries)
    if (e.baseline > 820 && e.text.rfind("CMake: bold-cmake", 0) == 0) project_entry = e;
  check(!project_entry.text.empty(), "状态栏显示当前工程段");
  if (!project_entry.text.empty())
    cm.mouse_down(project_entry.x + 1, project_entry.baseline - 7, false);
  PositionPainter cm_menu;
  cm.draw(cm_menu);
  PositionPainter::Entry sub_item;
  for (const auto& e : cm_menu.entries)
    if (e.text == "C++: subapp (Debug)") sub_item = e;
  check(!sub_item.text.empty() &&
            (cm.mouse_down(sub_item.x + 1, sub_item.baseline - 7, false), true),
        "状态栏工程菜单可切换到 sub 工程");
  PositionPainter sub_view;
  cm.draw(sub_view);
  cmake_rows = cmake_entries(sub_view);
  check(cmake_rows.size() == 2 && cmake_rows[0].bold && !cmake_rows[1].bold,
        "多 CMakeLists 切换选中工程后仅选中的 CMakeLists.txt 保持加粗黑体");

  // 状态栏构建/调试动作按钮：生成触发 F7，▶ 触发调试入口。
  RecordingProcessHost cm_process;
  cm.set_process_host(&cm_process);
  ui::KeyEvent f7_like;
  PositionPainter action_view;
  cm.draw(action_view);
  PositionPainter::Entry build_entry;
  PositionPainter::Entry debug_entry;
  for (const auto& e : action_view.entries) {
    if (e.baseline > 820 && e.text == "生成") build_entry = e;
    if (e.baseline > 820 && e.text == "▶") debug_entry = e;
  }
  check(!build_entry.text.empty() && !debug_entry.text.empty(),
        "状态栏显示生成与 ▶ 调试按钮");
  cm.mouse_down(build_entry.x + 1, build_entry.baseline - 7, false);
  const std::string sub_dir =
      core::from_path(fs::absolute(cmake_project / "sub").lexically_normal());
  check(cm_process.commands.size() == 1 &&
            cm_process.commands.back().find(sub_dir) != std::string::npos,
        "点击状态栏「生成」构建当前选中工程");
  cm_process.alive = false;
  cm_process.exit_code = 0;
  cm.poll_process();
  cm.mouse_down(debug_entry.x + 1, debug_entry.baseline - 7, false);
  PositionPainter debug_view;
  cm.draw(debug_view);
  check(painter_has_text(debug_view, "当前平台没有接调试客户端") ||
            painter_has_text(debug_view, "调试适配器不可用") ||
            cm.debugging(),
        "点击状态栏 ▶ 调试按钮进入调试入口而不是无响应");
  (void)f7_like;
}

void test_csv_editor_buttons_and_actions(const fs::path& root) {
  const fs::path dir = root / "csv-editor";
  write_file(dir / "data.csv", "name,age,city\nAlice,30,NY\nBob,7,San Francisco\n");
  write_file(dir / "notes.txt", "plain text\n");
  const std::string long_header(170, 'A');
  write_file(dir / "wide.csv",
             long_header + ",b,c\nVALUE_ROW,b,c\n");
  ui::Workspace ws(ui::Theme{});
  ws.set_metrics(8, 16, 20, 15);
  ws.resize(1440, 860);
  ws.open_folder(dir.string());
  ws.open_path((dir / "data.csv").string());
  PositionPainter before;
  ws.draw(before);
  PositionPainter::Entry csv_button;
  int csv_buttons = 0;
  bool old_split_buttons = false;
  for (const auto& e : before.entries) {
    if (e.baseline > 820 && e.text == "对齐/缩回 CSV") {
      csv_button = e;
      ++csv_buttons;
    }
    if (e.baseline > 820 && (e.text == "对齐 CSV" || e.text == "缩回 CSV"))
      old_split_buttons = true;
  }
  check(csv_buttons == 1 && !old_split_buttons,
        "打开 CSV 时底栏只显示一个「对齐/缩回 CSV」按钮");
  if (!csv_button.text.empty()) ws.mouse_down(csv_button.x + 1, csv_button.baseline - 7, false);
  check(ws.active_document_text() ==
            "name  ,age ,city\nAlice , 30 ,NY\nBob   ,  7 ,San Francisco\n",
        "点击单按钮第一次按列宽与数字对齐展开");
  PositionPainter after_align;
  ws.draw(after_align);
  csv_button = {};
  for (const auto& e : after_align.entries)
    if (e.baseline > 820 && e.text == "对齐/缩回 CSV") csv_button = e;
  check(!csv_button.text.empty(), "对齐后底栏仍保留同一个「对齐/缩回 CSV」按钮");
  if (!csv_button.text.empty())
    ws.mouse_down(csv_button.x + 1, csv_button.baseline - 7, false);
  check(ws.active_document_text() == "name,age,city\nAlice,30,NY\nBob,7,San Francisco\n",
        "再次点击同一按钮缩回移除字段两端空格恢复紧凑格式");

  // 长 CSV 行开启自动换行后，对齐应关闭换行：两行基线差保持单行高度，不再折行错位。
  ws.open_path((dir / "wide.csv").string());
  // 先打开自动换行，验证 CSV 对齐会关闭换行改为横向展开。
  ui::KeyEvent alt_z;
  alt_z.alt = true;
  alt_z.code = 'z';
  ws.key(alt_z);
  PositionPainter wide_before;
  ws.draw(wide_before);
  PositionPainter::Entry wide_button;
  double wrapped_gap = 0.0;
  double header_y = 0.0, value_y = 0.0;
  for (const auto& e : wide_before.entries) {
    if (e.baseline > 820 && e.text == "对齐/缩回 CSV") wide_button = e;
    if (e.x > 288.0 && e.baseline > 80.0 && e.baseline < 700.0) {
      if (e.text.find(long_header.substr(0, 40)) != std::string::npos &&
          (header_y == 0.0 || e.baseline < header_y))
        header_y = e.baseline;
      if (e.text.find("VALUE_ROW") != std::string::npos) value_y = e.baseline;
    }
  }
  if (header_y > 0 && value_y > header_y) wrapped_gap = value_y - header_y;
  check(!wide_button.text.empty() && wrapped_gap > 20.5,
        "宽 CSV 开启自动换行时确实会折行（测试前提）");
  if (!wide_button.text.empty())
    ws.mouse_down(wide_button.x + 1, wide_button.baseline - 7, false);
  PositionPainter wide_after;
  ws.draw(wide_after);
  header_y = 0.0;
  value_y = 0.0;
  double header_x_after = 0.0;
  for (const auto& e : wide_after.entries) {
    if (e.x > 288.0 && e.baseline > 80.0 && e.baseline < 700.0) {
      if (e.text.find(long_header.substr(0, 40)) != std::string::npos &&
          (header_y == 0.0 || e.baseline < header_y)) {
        header_y = e.baseline;
        header_x_after = e.x;
      }
      if (e.text.find("VALUE_ROW") != std::string::npos) value_y = e.baseline;
    }
  }
  check(header_y > 0 && value_y > header_y && std::abs((value_y - header_y) - 20.0) < 0.6,
        "对齐 CSV 关闭自动换行改为横向展开，列行恢复单行对齐");
  // 顶栏 26px、编辑区高 748px：底部横向滚动条落在 y≈823；点轨道中间应横向滚到能看到最右侧。
  ws.mouse_down(1100.0, 823.0, false);
  ws.mouse_up(1100.0, 823.0);
  PositionPainter wide_scrolled;
  ws.draw(wide_scrolled);
  double scrolled_x = 0.0;
  for (const auto& e : wide_scrolled.entries) {
    if (e.baseline > 80.0 && e.baseline < 700.0 &&
        e.text.find(long_header.substr(0, 40)) != std::string::npos) {
      scrolled_x = e.x;
      break;
    }
  }
  check(header_x_after > 0.0 && scrolled_x < header_x_after - 50.0,
        "CSV 横向展开后底部横向滚动条可点击查看最右侧内容");

  ws.open_path((dir / "notes.txt").string());
  PositionPainter plain_view;
  ws.draw(plain_view);
  bool csv_button_on_plain = false;
  for (const auto& e : plain_view.entries)
    if (e.baseline > 820 && e.text == "对齐/缩回 CSV") csv_button_on_plain = true;
  check(!csv_button_on_plain, "非 CSV 文件不显示「对齐/缩回 CSV」按钮");
  if (!csv_button.text.empty()) {
    ws.open_path((dir / "data.csv").string());
    PositionPainter again;
    ws.draw(again);
    bool restored = false;
    for (const auto& e : again.entries)
      if (e.baseline > 820 && e.text == "对齐/缩回 CSV") restored = true;
    check(restored, "切回 CSV 后底栏按钮重新出现");
  }
}

void test_run_cpp_debug_toolbar_and_folds(const fs::path& root) {
  const auto click_menu = [](ui::Workspace& ws, const std::string& title,
                             const std::string& item) {
    PositionPainter p;
    ws.draw(p);
    bool opened = false;
    for (const auto& e : p.entries) {
      if (e.text != title || e.baseline >= 30) continue;
      ws.mouse_down(e.x + 1, e.baseline - 17 + 10, false);
      opened = true;
      break;
    }
    if (!opened) return false;
    PositionPainter m;
    ws.draw(m);
    for (const auto& e : m.entries) {
      if (e.text != item) continue;
      ws.mouse_down(e.x + 1, e.baseline - 17 + 10, false);
      return true;
    }
    return false;
  };

  // 1) 运行菜单直接运行 C++ 程序：优先 launch.json 的 C++ 配置的 program/args。
  const fs::path project = root / "run-cpp-menu";
  write_file(project / "main.cpp", "int main() { return 0; }\n");
  write_file(project / "app", "placeholder\n");
  write_file(project / ".quanta" / "launch.json", R"JSON({
    "configurations": [{
      "name": "C++: app (Debug)",
      "type": "cppdbg",
      "program": "${workspaceFolder}/app",
      "args": ["--flag", "value"]
    }]
  })JSON");
  RecordingProcessHost process;
  ui::Workspace ws(ui::Theme{});
  ws.set_metrics(8, 16, 20, 15);
  ws.resize(1280, 860);
  ws.set_process_host(&process);
  ws.open_folder(project.string());
  ws.open_path((project / "main.cpp").string());
  check(click_menu(ws, "运行", "非调试运行 C++ 程序"), "运行菜单 C++ 分组提供直接运行 C++ 程序");
  check(process.commands.size() == 1 &&
            process.commands.back().find("app") != std::string::npos &&
            process.commands.back().find("--flag") != std::string::npos &&
            process.commands.back().find("value") != std::string::npos,
        "运行 C++ 程序使用 launch.json 配置的 program 与 args");
  process.alive = false;
  process.exit_code = 0;
  ws.poll_process();

  // 无配置的单个 C++ 文件不再回退 g++ 直编单文件。
  const fs::path single_file = root / "run-cpp-fallback.cpp";
  write_file(single_file, "int main() { return 0; }\n");
  RecordingProcessHost fallback_process;
  ui::Workspace single(ui::Theme{});
  single.set_metrics(8, 16, 20, 15);
  single.resize(1280, 860);
  single.set_process_host(&fallback_process);
  single.open_path(single_file.string());
  check(click_menu(single, "运行", "非调试运行 C++ 程序") == false ||
            fallback_process.commands.empty(),
        "无 C++ 配置时非调试运行不回退单文件 g++ 编译");
  if (single.process_running()) {
    single.stop_process();
    single.poll_process();
  }

  // 2) 调试菜单补齐单步/进入/跳出 + 浮动调试工具栏可点击。
  const fs::path dbg = root / "debug-toolbar-menu";
  const fs::path dbg_src = dbg / "main.cpp";
  const fs::path dbg_bin = dbg / "app";
  write_file(dbg_src, "int main() { return 0; }\n");
  write_file(dbg_bin, "placeholder\n");
  std::error_code tec;
  fs::last_write_time(dbg_bin, fs::last_write_time(dbg_src) + std::chrono::seconds(2), tec);
  write_file(dbg / ".quanta" / "launch.json", R"JSON({
    "configurations": [{
      "name": "C++: app (Debug)",
      "type": "cppdbg",
      "program": "${workspaceFolder}/app"
    }]
  })JSON");
  core::DapClient dap;
  auto tr = std::make_unique<ScriptedTransport>();
  ScriptedTransport* transport = tr.get();
  dap.attach(std::move(tr));
  ui::Workspace dws(ui::Theme{});
  dws.set_metrics(8, 16, 20, 15);
  dws.resize(1280, 860);
  dws.set_dap_client(&dap);
  dws.open_path(dbg_src.string());
  ui::KeyEvent f5;
  f5.key = ui::Key::F5;
  dws.key(f5);
  check(dws.debugging(), "调试会话启动后显示浮动工具栏");
  dws.debug_on_stopped("breakpoint");
  {
    PositionPainter menu_check;
    dws.draw(menu_check);
    auto click_title = [&] {
      for (const auto& e : menu_check.entries) {
        if (e.text == "运行" && e.baseline < 30) {
          dws.mouse_down(e.x + 1, e.baseline - 7, false);
          return true;
        }
      }
      return false;
    };
    check(click_title(), "打开调试菜单");
    PositionPainter dbg_menu;
    dws.draw(dbg_menu);
    check(painter_has_exact(dbg_menu, "下一步（单步跳过）") &&
              painter_has_exact(dbg_menu, "进入函数（单步进入）") &&
              painter_has_exact(dbg_menu, "跳出函数（单步跳出）"),
          "运行菜单列出下一步、进入函数、跳出函数");
    bool handled = false;
    for (const auto& e : dbg_menu.entries) {
      if (e.text != "下一步（单步跳过）") continue;
      dws.mouse_down(e.x + 1, e.baseline - 5, false);
      handled = true;
      break;
    }
    check(handled, "点击调试菜单下一步");
    const auto menu_reqs = dap_requests(transport->outgoing);
    check(last_dap_request(menu_reqs, "next") != nullptr,
          "调试菜单下一步向 DAP 发送 next 请求");
  }
  // 浮动工具栏现在是图标按钮：用 Nerd Symbols 里的 Codicons，悬停显示文字说明。
  const auto find_toolbar_icon = [&](const std::string& glyph) {
    PositionPainter p;
    dws.draw(p);
    for (const auto& e : p.entries)
      if (e.text == glyph && e.baseline < 200) return e;
    return PositionPainter::Entry{};
  };
  const auto click_toolbar_icon = [&](const std::string& glyph) {
    const PositionPainter::Entry e = find_toolbar_icon(glyph);
    if (e.text != glyph) return false;
    dws.mouse_down(e.x + 4, e.baseline, false);
    return true;
  };
  {
    bool all = true;
    for (const char* glyph : {"\ueacf", "\uead1", "\uead6", "\uead4", "\uead5", "\uead2",
                              "\uead7"})
      if (find_toolbar_icon(glyph).text != glyph) all = false;
    check(all, "浮动调试工具栏包含继续/暂停/下一步/进入函数/跳出函数/重启/停止图标");
    const PositionPainter::Entry step = find_toolbar_icon("\uead6");
    int cursor_kind = -1;
    dws.on_cursor = [&](int kind) { cursor_kind = kind; };
    dws.mouse_move(step.x + 4, step.baseline);
    check(cursor_kind == 4, "浮动调试工具栏按钮悬停显示手型指针而不是文本工字光标");
    dws.on_cursor = nullptr;
    PositionPainter tip;
    dws.draw(tip);
    check(painter_has_exact(tip, "下一步（单步跳过）"), "浮动调试工具栏图标悬停显示文字说明");
  }
  {
    // 左侧三点手柄：按住拖动整条工具栏，位置随之移动
    const PositionPainter::Entry grip = find_toolbar_icon("\ueb10");
    check(grip.text == "\ueb10", "浮动调试工具栏左侧有拖动手柄");
    const PositionPainter::Entry before = find_toolbar_icon("\uead6");
    const double gx = grip.x + 6;
    dws.mouse_down(gx, grip.baseline - 4, false);
    dws.mouse_move(gx - 40, grip.baseline - 4 - 24);
    dws.mouse_up(gx - 40, grip.baseline - 4 - 24);
    PositionPainter moved;
    dws.draw(moved);
    double moved_x = -1;
    for (const auto& e : moved.entries)
      if (e.text == "\uead6" && e.baseline < 200) moved_x = e.x;
    check(moved_x >= 0 && moved_x < before.x - 20, "拖动三点手柄能移动浮动调试工具栏");
    dws.mouse_move(-1, -1);
  }
  {
    const size_t before = dap_requests(transport->outgoing).size();
    check(click_toolbar_icon("\uead6") &&
              dap_requests(transport->outgoing).size() > before &&
              last_dap_request(dap_requests(transport->outgoing), "next") != nullptr,
          "浮动工具栏下一步发送 next");
  }
  {
    const size_t before = dap_requests(transport->outgoing).size();
    check(click_toolbar_icon("\uead4") &&
              dap_requests(transport->outgoing).size() > before &&
              last_dap_request(dap_requests(transport->outgoing), "stepIn") != nullptr,
          "浮动工具栏进入函数发送 stepIn");
  }
  {
    const size_t before = dap_requests(transport->outgoing).size();
    check(click_toolbar_icon("\uead5") &&
              dap_requests(transport->outgoing).size() > before &&
              last_dap_request(dap_requests(transport->outgoing), "stepOut") != nullptr,
          "浮动工具栏跳出函数发送 stepOut");
  }
  {
    const size_t before = dap_requests(transport->outgoing).size();
    check(click_toolbar_icon("\ueacf") &&
              dap_requests(transport->outgoing).size() > before &&
              last_dap_request(dap_requests(transport->outgoing), "continue") != nullptr,
          "浮动工具栏继续发送 continue");
  }
  dws.debug_on_stopped("breakpoint");
  check(click_toolbar_icon("\uead7") && !dws.debugging(), "浮动工具栏停止结束调试");
  check(find_toolbar_icon("\uead6").text != "\uead6", "调试结束后浮动工具栏自动隐藏");
  dap.stop();

  // 3) 代码折叠默认关闭（不显示折叠箭头），视图菜单可手动开启/关闭。
  const fs::path fold_file = root / "fold-default.py";
  write_file(fold_file, "def demo():\n    return 1\n\ndemo()\n");
  ui::Workspace fws(ui::Theme{});
  fws.set_metrics(8, 16, 20, 15);
  fws.resize(1280, 860);
  fws.open_path(fold_file.string());
  check(!fws.code_folds_enabled(), "代码折叠默认关闭，避免默认露出折叠按钮误触");
  check(click_menu(fws, "视图", "代码折叠") && fws.code_folds_enabled(),
        "视图菜单「代码折叠」可手动开启");
  check(click_menu(fws, "视图", "代码折叠") && !fws.code_folds_enabled(),
        "视图菜单「代码折叠」可再次关闭");
}


void test_debug_inline_hover_and_variables_tree(const fs::path& root) {
  const fs::path src = root / "debug-inline-hover.cpp";
  write_file(src, "int i = 10;\nvoid f() {\n  i = i + 1;\n  return;\n}\n");
  ui::Workspace ws(ui::Theme{});
  ws.set_metrics(8, 16, 20, 15);
  ws.resize(1280, 860);
  ws.open_path(src.string());
  ws.debug_on_stopped("breakpoint");
  ws.debug_on_stack({core::DapFrame{1, "f", core::from_path(src), 3}});
  ws.debug_on_variables({core::DapVar{"i", "10", "int", 0},
                         core::DapVar{"flag", "true", "bool", 0},
                         core::DapVar{"vec", "{1, 2}", "std::vector<int>", 0}});
  PositionPainter p1;
  ws.draw(p1);
  int i10_lines = 0;
  bool flag_inline = false;
  bool vec_inline = false;
  double hover_x = 0, hover_y = 0;
  for (const auto& e : p1.entries) {
    if (e.x > 400.0 && e.baseline > 80.0 && e.baseline < 400.0 &&
        e.text.rfind("i = 10", 0) == 0)
      ++i10_lines;
    if (e.x > 400.0 && e.baseline > 80.0 && e.baseline < 400.0 &&
        e.text.find("i = 10, flag = true") != std::string::npos)
      flag_inline = true;
    if (e.x > 400.0 && e.baseline > 80.0 && e.baseline < 400.0 &&
        e.text.find("vec") != std::string::npos)
      vec_inline = true;
    if (e.x > 288.0 && e.baseline > 100.0 && e.baseline < 130.0 && hover_x == 0 &&
        e.text.find("int") == std::string::npos) {
      const size_t pos = e.text.find('i');
      if (pos != std::string::npos) {
        hover_x = e.x + static_cast<double>(pos) * 8.0 + 2.0;
        hover_y = e.baseline - 5.0;
      }
    }
  }
  check(i10_lines >= 2 && flag_inline && !vec_inline,
        "调试行内值按行显示简单变量并随暂停行补充全部简单变量，复杂容器不显示");

  ws.debug_on_variables({core::DapVar{"i", "11", "int", 0},
                         core::DapVar{"flag", "false", "bool", 0},
                         core::DapVar{"vec", "{3}", "std::vector<int>", 0}});
  PositionPainter p2;
  ws.draw(p2);
  int i11_lines = 0;
  bool old_inline = false, new_flag_inline = false;
  for (const auto& e : p2.entries) {
    if (e.x > 400.0 && e.baseline > 80.0 && e.baseline < 400.0 &&
        e.text.rfind("i = 11", 0) == 0)
      ++i11_lines;
    if (e.x > 400.0 && e.baseline > 80.0 && e.baseline < 400.0 &&
        e.text.find("i = 10") != std::string::npos)
      old_inline = true;
    if (e.x > 400.0 && e.baseline > 80.0 && e.baseline < 400.0 &&
        e.text.find("i = 11, flag = false") != std::string::npos)
      new_flag_inline = true;
  }
  check(i11_lines >= 2 && !old_inline && new_flag_inline,
        "单步修改变量后，声明行与使用行的行内值同步更新且不保留旧值");

  check(hover_x > 0, "定位调试悬停变量 i");
  if (hover_x > 0) {
    ws.mouse_move(hover_x, hover_y);
    std::this_thread::sleep_for(std::chrono::milliseconds(320));
    ws.lsp_tick();
    PositionPainter p3;
    ws.draw(p3);
    bool hover_ok = false;
    for (const auto& e : p3.entries)
      if (e.text.find("i = 11") != std::string::npos &&
          e.text.find("(int)") != std::string::npos)
        hover_ok = true;
    check(hover_ok, "调试暂停时鼠标悬停变量显示当前值与类型");
  }

  // DapClient 异步求值带独立回调，响应不会和其他求值串台。
  {
    auto tr = std::make_unique<ScriptedTransport>();
    ScriptedTransport* st = tr.get();
    core::DapClient dap;
    dap.attach(std::move(tr));
    check(dap.start("gdb", "."), "启动脚本化 DAP 客户端");
    std::string eval_value;
    bool eval_ok = false;
    const int seq = dap.evaluate_async("outer.inner", "hover",
                                       [&](const std::string& value, bool ok) {
                                         eval_value = value;
                                         eval_ok = ok;
                                       });
    bool sent_hover = false;
    for (const auto& req : dap_requests(st->outgoing)) {
      if (req.seq != seq || req.command != "evaluate") continue;
      const core::Json* ctx = req.arguments.find("context");
      sent_hover = ctx && ctx->is_string() && ctx->str() == "hover";
    }
    st->incoming += dap_frame(dap_response(seq, "evaluate", R"({"result":"42"})"));
    dap.pump();
    check(sent_hover && eval_ok && eval_value == "42",
          "调试悬停表达式通过带独立回调的 DAP evaluate 返回结果");
    dap.stop();
  }

  // C++ 同名变量遮蔽：外层 i 与循环内 i 按词法作用域分别绑定，外层不跟内层乱变。
  {
    const fs::path shadow_src = root / "debug-shadow.cpp";
    write_file(shadow_src,
               "int main() {\n"
               "  int i = 7;\n"
               "  for (int j = 0; j < 3; ++j) {\n"
               "    int i = 999;\n"
               "    i = i + 1;\n"
               "    std::printf(\"test i %d\\n\", i);\n"
               "  }\n"
               "  // return i;\n"
               "  /* i = i + 1; */\n"
               "  return i;\n"
               "}\n");
    ui::Workspace sw(ui::Theme{});
    sw.set_metrics(8, 16, 20, 15);
    sw.resize(1280, 860);
    sw.open_path(shadow_src.string());
    sw.debug_on_stopped("breakpoint");
    sw.debug_on_stack({core::DapFrame{1, "main", core::from_path(shadow_src), 5}});
    sw.debug_on_variables({core::DapVar{"i", "1000", "int", 0},
                           core::DapVar{"j", "1", "int", 0},
                           core::DapVar{"i #2", "7", "int", 0}});
    PositionPainter sp;
    sw.draw(sp);
    int outer7 = 0;
    int inner1000 = 0;
    double outer_hover_x = 0, outer_hover_y = 0;
    double inner_hover_x = 0, inner_hover_y = 0;
    for (const auto& e : sp.entries) {
      if (e.x > 400.0 && e.baseline > 80.0 && e.baseline < 500.0) {
        if (e.text == "i = 7") ++outer7;
        if (e.text.rfind("i = 1000", 0) == 0) ++inner1000;
      }
      if (e.x > 288.0 && e.baseline > 100.0 && e.baseline < 135.0) {
        const size_t p = e.text.find("i = ");
        if (p != std::string::npos && outer_hover_x == 0) {
          outer_hover_x = e.x + static_cast<double>(p) * 8.0 + 2.0;
          outer_hover_y = e.baseline - 5.0;
        }
      }
      if (e.x > 288.0 && e.baseline > 180.0 && e.baseline < 205.0) {
        const size_t p = e.text.find("i =");
        if (p != std::string::npos && inner_hover_x == 0) {
          inner_hover_x = e.x + static_cast<double>(p) * 8.0 + 2.0;
          inner_hover_y = e.baseline - 5.0;
        }
      }
    }
    check(outer7 == 2 && inner1000 == 3,
          "同名遮蔽变量按作用域显示：外层 i 保持 7，内层 i 显示 1000，注释行不显示行内值");
    check(outer_hover_x > 0 && inner_hover_x > 0, "定位内外层 i 的悬停位置");
    if (outer_hover_x > 0) {
      sw.mouse_move(outer_hover_x, outer_hover_y);
      std::this_thread::sleep_for(std::chrono::milliseconds(320));
      sw.lsp_tick();
      PositionPainter hp;
      sw.draw(hp);
      bool outer_ok = false;
      for (const auto& e : hp.entries)
        if (e.text.find("i = 7") != std::string::npos &&
            e.text.find("(int)") != std::string::npos &&
            e.text.find("外层") != std::string::npos)
          outer_ok = true;
      check(outer_ok, "悬停外层 i 显示外层实际值 7 而非内层值");
    }
    if (inner_hover_x > 0) {
      sw.mouse_move(inner_hover_x, inner_hover_y);
      std::this_thread::sleep_for(std::chrono::milliseconds(320));
      sw.lsp_tick();
      PositionPainter hp;
      sw.draw(hp);
      bool inner_ok = false;
      for (const auto& e : hp.entries)
        if (e.text.find("i = 1000") != std::string::npos &&
            e.text.find("(int)") != std::string::npos)
          inner_ok = true;
      check(inner_ok, "悬停内层 i 显示内层实际值 1000");
    }
    // 停在内部重声明那一行时 gdb 已返回内层 i=0 与外层 i #2=7，外层仍须显示 7。
    sw.debug_on_stopped("breakpoint");
    sw.debug_on_stack({core::DapFrame{1, "main", core::from_path(shadow_src), 4}});
    sw.debug_on_variables({core::DapVar{"i", "0", "int", 0},
                           core::DapVar{"j", "0", "int", 0},
                           core::DapVar{"i #2", "7", "int", 0}});
    PositionPainter dp;
    sw.draw(dp);
    int decl_outer7 = 0;
    bool decl_inner0 = false;
    for (const auto& e : dp.entries) {
      if (e.x > 400.0 && e.baseline > 80.0 && e.baseline < 500.0) {
        if (e.text == "i = 7") ++decl_outer7;
        if (e.text.rfind("i = 0", 0) == 0) decl_inner0 = true;
      }
    }
    check(decl_outer7 == 2 && decl_inner0,
          "停在内层声明行时外层 i 仍显示 7，内层 i 显示 0");
  }

  // 变量回调早于栈帧回调到达时，栈帧到位后也要补算行内值。
  {
    ui::Workspace wo(ui::Theme{});
    wo.set_metrics(8, 16, 20, 15);
    wo.resize(1280, 860);
    wo.open_path(src.string());
    wo.debug_on_stopped("breakpoint");
    wo.debug_on_variables({core::DapVar{"i", "12", "int", 0}});
    wo.debug_on_stack({core::DapFrame{1, "f", core::from_path(src), 3}});
    PositionPainter po;
    wo.draw(po);
    bool found = false;
    for (const auto& e : po.entries)
      if (e.x > 400.0 && e.baseline > 80.0 && e.baseline < 400.0 &&
          e.text.find("i = 12") != std::string::npos)
        found = true;
    check(found, "变量先于栈帧回调到达时，栈帧到位后立即补算行内值");
  }

  // 长行/自动换行时行内变量标签改为右侧叠加显示，不被行尾挤出视口。
  {
    ui::Workspace wl(ui::Theme{});
    wl.set_metrics(8, 16, 20, 15);
    wl.resize(900, 600);
    const fs::path long_src = root / "debug-long-inline.cpp";
    write_file(long_src, "int x = 1; // " + std::string(180, 'z') + "\n");
    wl.open_path(long_src.string());
    wl.debug_on_stopped("breakpoint");
    wl.debug_on_stack({core::DapFrame{1, "f", core::from_path(long_src), 1}});
    wl.debug_on_variables({core::DapVar{"x", "42", "int", 0}});
    ui::KeyEvent alt_z;
    alt_z.alt = true;
    alt_z.code = 'z';
    wl.key(alt_z);
    PositionPainter pl;
    wl.draw(pl);
    bool long_found = false;
    for (const auto& e : pl.entries)
      if (e.text.find("x = 42") != std::string::npos) long_found = true;
    check(long_found, "长行开启自动换行后行内变量值仍显示在可视区域");
  }

  // DapClient 合并 gdb 的 Arguments + Locals 两个作用域，避免只看到入参。
  {
    auto tr = std::make_unique<ScriptedTransport>();
    ScriptedTransport* st = tr.get();
    core::DapClient dap;
    dap.attach(std::move(tr));
    dap.start("gdb", ".");
    std::vector<core::DapVar> merged;
    dap.on_variables = [&](const std::vector<core::DapVar>& vars) { merged = vars; };
    dap.select_frame(7);
    int scopes_seq = 0;
    for (const auto& req : dap_requests(st->outgoing))
      if (req.command == "scopes") scopes_seq = req.seq;
    st->incoming += dap_frame(dap_response(
        scopes_seq, "scopes",
        R"({"scopes":[{"name":"Arguments","variablesReference":11},{"name":"Locals","variablesReference":12}]})"));
    dap.pump();
    std::vector<ScriptedDapRequest> var_reqs;
    for (const auto& req : dap_requests(st->outgoing))
      if (req.command == "variables") var_reqs.push_back(req);
    check(var_reqs.size() == 2, "gdb Arguments/Locals 两个作用域都会请求变量");
    for (const auto& req : var_reqs) {
      const core::Json* ref = req.arguments.find("variablesReference");
      const int r = ref && ref->is_number() ? static_cast<int>(ref->number()) : 0;
      if (r == 11)
        st->incoming += dap_frame(dap_response(
            req.seq, "variables", R"({"variables":[{"name":"arg","value":"7","type":"int"}]})"));
      else if (r == 12)
        st->incoming += dap_frame(dap_response(
            req.seq, "variables", R"({"variables":[{"name":"local","value":"8","type":"int"}]})"));
    }
    dap.pump();
    bool has_arg = false, has_local = false;
    for (const auto& v : merged) {
      if (v.name == "arg") has_arg = true;
      if (v.name == "local") has_local = true;
    }
    check(has_arg && has_local, "DapClient 合并 Arguments 与 Locals 变量，局部变量不再丢失");
    dap.stop();
  }

  // 左侧变量树：点击展开复杂变量向 DAP 请求子成员并显示，再点击折叠。
  {
    auto tr = std::make_unique<ScriptedTransport>();
    ScriptedTransport* st = tr.get();
    core::DapClient dap;
    dap.attach(std::move(tr));
    dap.start("gdb", ".");
    ui::Workspace ws2(ui::Theme{});
    ws2.set_metrics(8, 16, 20, 15);
    ws2.resize(1280, 860);
    ws2.set_dap_client(&dap);
    ws2.open_path(src.string());
    ws2.toggle_debug_panel();
    ws2.debug_on_stopped("breakpoint");
    ws2.debug_on_stack({core::DapFrame{1, "f", core::from_path(src), 3}});
    ws2.debug_on_variables({core::DapVar{"obj", "{...}", "Point", 42},
                            core::DapVar{"x", "1", "int", 0}});
    PositionPainter tp;
    ws2.draw(tp);
    double obj_x = 0, obj_y = 0;
    for (const auto& e : tp.entries) {
      if (e.text == "obj" && e.x >= 48.0 && e.x < 288.0) {
        obj_x = e.x + 2.0;
        obj_y = e.baseline - 5.0;
        break;
      }
    }
    check(obj_x > 0, "变量面板显示复杂变量 obj");
    if (obj_x > 0) ws2.mouse_down(obj_x, obj_y, false);
    int var_seq = 0;
    for (const auto& req : dap_requests(st->outgoing)) {
      if (req.command != "variables") continue;
      const core::Json* ref = req.arguments.find("variablesReference");
      if (ref && ref->is_number() && static_cast<int>(ref->number()) == 42) var_seq = req.seq;
    }
    check(var_seq > 0, "点击变量 obj 向 DAP 请求子成员");
    if (var_seq > 0) {
      st->incoming += dap_frame(dap_response(
          var_seq, "variables",
          R"({"variables":[{"name":"inner","value":"2","type":"int","variablesReference":0}]})"));
      dap.pump();
    }
    PositionPainter tp2;
    ws2.draw(tp2);
    bool child_name = false, child_value = false;
    for (const auto& e : tp2.entries) {
      if (e.x >= 48.0 && e.x < 288.0) {
        if (e.text == "inner") child_name = true;
        if (e.text == "= 2") child_value = true;
      }
    }
    check(child_name && child_value, "变量树展开显示子成员 inner = 2");
    dap.stop();
  }
}

void test_top_menu_commands(const fs::path& root) {
  const fs::path source = root / "menu-command.cpp";
  const std::string content = "int selected;\n";
  write_file(source, content);
  ui::Workspace workspace(ui::Theme{});
  workspace.set_metrics(8, 16, 20, 15);
  workspace.resize(1280, 860);
  workspace.open_path(source.string());
  MemoryClipboard clipboard;
  workspace.set_clipboard(&clipboard);
  const auto click = [&](const std::string& label, bool title = false) {
    PositionPainter painter;
    workspace.draw(painter);
    for (const auto& entry : painter.entries) {
      if (entry.text != label || (title && entry.baseline >= 30)) continue;
      workspace.mouse_down(entry.x + 1,
                           entry.baseline - painter.ascent() + painter.line_height() / 2, false);
      return true;
    }
    return false;
  };
  const auto shown = [&](std::string_view needle) {
    PositionPainter painter;
    workspace.draw(painter);
    return std::any_of(painter.entries.begin(), painter.entries.end(), [&](const auto& entry) {
      return entry.text.find(needle) != std::string::npos;
    });
  };
  ui::KeyEvent escape;
  escape.key = ui::Key::Escape;
  check(click("文件") && click("新建") && workspace.title().find("未命名") != std::string::npos,
        "顶部文件菜单执行新建");
  ui::KeyEvent close;
  close.ctrl = true;
  close.code = 'w';
  workspace.key(close);
  check(click("编辑") && click("查找…") && shown("查找"), "顶部编辑菜单打开查找框");
  workspace.key(escape);
  check(click("选择") && click("全选"), "顶部选择菜单执行全选");
  ui::KeyEvent copy;
  copy.ctrl = true;
  copy.code = 'c';
  workspace.key(copy);
  check(clipboard.value == content, "菜单全选范围可完整复制");
  check(click("转到") && click("转到行…") && shown("跳转到行"), "顶部转到菜单打开转到行");
  workspace.key(escape);
  check(click("视图") && click("命令面板") && shown("命令"), "顶部视图菜单打开命令面板");
  workspace.key(escape);
  check(click("视图") && shown("输出面板") && shown("清空输出") &&
            shown("重新启动语言服务器") && click("输出面板") && shown("输出"),
        "顶部视图菜单包含输出面板/清空输出/重启语言服务器并打开输出面板");
  check(click("生成") && shown("新增 C++ 配置…") && shown("构建项目") &&
            shown("清理并重新构建") && shown("新增 Python 配置…") &&
            shown("开关 IPython 面板") && !shown("运行 C++ 程序") &&
            !shown("编译当前文件") && !shown("运行任务…"),
        "生成菜单按 C++/Python 分组：新增配置、构建、清理重建与 IPython 开关");
  workspace.key(escape);
  check(click("运行") && shown("开始调试 / 继续") && shown("暂停调试") &&
            shown("下一步（单步跳过）") && shown("进入函数（单步进入）") &&
            shown("跳出函数（单步跳出）") && shown("选择运行项目…") &&
            shown("重新启动调试") && shown("停止调试") &&
            shown("非调试运行 C++ 程序") && shown("非调试运行 Python 文件") &&
            shown("在 IPython 中运行当前文件") && shown("发送到 IPython") &&
            shown("重启 IPython（清空变量）") && shown("清空 IPython 控制台") &&
            shown("附加到 Python 调试端口…") && shown("切换断点") &&
            shown("设置条件断点…") && shown("删除所有断点") &&
            shown("求值表达式…") && shown("添加监视…") && shown("清除所有监视") &&
            shown("打开调试控制台") && shown("切换未捕获异常断点") &&
            shown("切换已捕获异常断点") && !shown("编译当前文件") &&
            !shown("运行任务…") && !shown("选择 C++ 构建目标…"),
        "运行菜单包含调试控制、C++/Python 运行与 IPython、调试工具分组项");
  bool build_has_headers = false;
  bool run_has_headers = false;
  for (const auto& m : workspace.menus()) {
    if (m.title == "生成") {
      bool cpp = false, py = false;
      for (const auto& e : m.entries) {
        if (e.header && e.label == "C++") cpp = true;
        if (e.header && e.label == "Python") py = true;
      }
      build_has_headers = cpp && py;
    }
    if (m.title == "运行") {
      bool cpp = false, py = false, tools = false;
      for (const auto& e : m.entries) {
        if (e.header && e.label == "C++") cpp = true;
        if (e.header && e.label == "Python") py = true;
        if (e.header && e.label == "调试工具") tools = true;
      }
      run_has_headers = cpp && py && tools;
    }
  }
  check(build_has_headers && run_has_headers,
        "生成/运行菜单分别包含 C++、Python（及调试工具）分组标题");
  workspace.key(escape);
  ui::KeyEvent palette;
  palette.ctrl = true;
  palette.shift = true;
  palette.code = 'p';
  workspace.key(palette);
  workspace.text("C++");
  PositionPainter header_query_view;
  workspace.draw(header_query_view);
  check(!painter_has_exact(header_query_view, "生成：C++") &&
            !painter_has_exact(header_query_view, "运行：C++"),
        "命令面板不包含分组 header");
  workspace.key(escape);
  check(click("运行") && click("添加监视…") && shown("监视表达式"),
        "运行菜单可点击添加监视");
  workspace.key(escape);
  ui::KeyEvent alt_r;
  alt_r.alt = true;
  alt_r.code = 'r';
  workspace.key(alt_r);
  check(shown("开始调试 / 继续") && !shown("打开最近的文件…"), "Alt+R 打开运行菜单");
  workspace.key(escape);
  ui::KeyEvent alt_d;
  alt_d.alt = true;
  alt_d.code = 'd';
  workspace.key(alt_d);
  check(shown("选择运行项目…") && !shown("打开最近的文件…"), "Alt+D 作为运行菜单兼容入口");
  workspace.key(escape);
  const int terminals = workspace.term_tab_count();
  check(click("终端", true) && click("新建终端") && workspace.term_tab_count() == terminals + 1,
        "顶部终端菜单新建终端标签");
  check(click("帮助") && click("关于") && shown("Quanta 原生 IDE"), "顶部帮助菜单打开关于");
  workspace.key(escape);
}


void test_run_project_picker(const fs::path& root) {
  const fs::path project = root / "run-project-picker";
  write_file(project / "a" / "CMakeLists.txt", "add_executable(one one.cpp)\n");
  write_file(project / "a" / "one.cpp", "int main() { return 0; }\n");
  write_file(project / "b" / "CMakeLists.txt", "add_executable(two two.cpp)\n");
  write_file(project / "b" / "two.cpp", "int main() { return 0; }\n");
  write_file(project / "a.py", "print('a')\n");
  write_file(project / "c.py", "print('c')\n");
  write_file(project / ".quanta" / "launch.json", R"JSON({
    "configurations": [
      {"name":"CppA","type":"cppdbg","program":"${command:cmake.launchTargetPath}",
       "cmakeLists":"${workspaceFolder}/a/CMakeLists.txt",
       "buildDirectory":"${workspaceFolder}/out-a","target":"one"},
      {"name":"PyA","type":"debugpy","program":"${workspaceFolder}/a.py"}
    ]
  })JSON");
  RecordingProcessHost process;
  ui::Workspace ws(ui::Theme{});
  ws.set_metrics(8, 16, 20, 15);
  ws.resize(1280, 860);
  ws.set_process_host(&process);
  ws.open_folder(project.string());
  ws.choose_run_project();
  PositionPainter picker;
  ws.draw(picker);
  const auto has = [&](const std::string& needle) {
    return std::any_of(picker.entries.begin(), picker.entries.end(), [&](const auto& e) {
      return e.text.find(needle) != std::string::npos;
    });
  };
  check(has("C++ 配置 · CppA") && has("C++ 目标 · one") && has("C++ 目标 · two") &&
            has("Python 配置 · PyA") && has("Python 文件 · c.py"),
        "选择运行项目列出已有 C++/Python 配置、CMake 目标与 Python 文件");
  ws.text("two");
  ui::KeyEvent enter;
  enter.key = ui::Key::Enter;
  ws.key(enter);
  core::LaunchLoadResult doc = core::load_launch_config(project.string());
  bool cpp_updated = false;
  for (const auto& cfg : doc.configs) {
    if (!cfg.is_cpp() || cfg.name != "CppA") continue;
    cpp_updated = cfg.target == "two" &&
                  cfg.cmake_lists.find("b/CMakeLists.txt") != std::string::npos &&
                  cfg.build_directory.find("b/build") != std::string::npos;
  }
  const std::string expected_b_lists =
      core::from_path(fs::absolute(project / "b" / "CMakeLists.txt").lexically_normal());
  const std::string expected_b_build =
      core::from_path(fs::absolute(project / "b" / "build").lexically_normal());
  check(doc.ok && doc.configs.size() == 2 && cpp_updated &&
            ws.active_cpp_config() == "CppA" &&
            ws.active_cmake_lists() == expected_b_lists &&
            ws.active_build_dir() == expected_b_build,
        "选择 C++ 目标只改已有配置字段并同步当前构建上下文，不新增 JSON 配置");
  ws.choose_run_project();
  ws.text("c.py");
  ws.key(enter);
  doc = core::load_launch_config(project.string());
  bool py_updated = false;
  for (const auto& cfg : doc.configs) {
    if (cfg.is_python() && cfg.name == "PyA")
      py_updated = cfg.program.find("c.py") != std::string::npos;
  }
  check(doc.ok && doc.configs.size() == 2 && py_updated,
        "选择 Python 文件只改已有 Python 配置的 program 字段");
  ws.run_python_program();
  check(process.commands.size() == 1 &&
            process.commands.back().find("c.py") != std::string::npos,
        "非调试运行 Python 使用选中 Python 配置的 program");
  process.alive = false;
  process.exit_code = 0;
  ws.poll_process();

  // 生成 → 新增 C++ 配置：清空的 .quanta/launch.json 只新增一条 C++ 配置，不复活旧模板/不夹带 Python。
  const fs::path cpp_single = root / "run-menu-single-cpp";
  write_file(cpp_single / "CMakeLists.txt", "add_executable(demo demo.cpp)\n");
  write_file(cpp_single / "demo.cpp", "int main() { return 0; }\n");
  write_file(cpp_single / "main.py", "print('py')\n");
  write_file(cpp_single / ".quanta" / "launch.json", "");
  write_file(cpp_single / ".vscode" / "launch.json", R"({
    "configurations": [{"name":"(gdb) 启动","type":"cppdbg","program":"${command:cmake.launchTargetPath}"}]
  })");
  ui::Workspace cpp_ws(ui::Theme{});
  cpp_ws.set_metrics(8, 16, 20, 15);
  cpp_ws.resize(1280, 860);
  cpp_ws.open_folder(cpp_single.string());
  cpp_ws.open_path((cpp_single / "demo.cpp").string());
  const auto click_menu = [&](ui::Workspace& target, const std::string& title,
                              const std::string& item) {
    PositionPainter top;
    target.draw(top);
    for (const auto& e : top.entries) {
      if (e.text == title && e.baseline < 30.0) {
        target.mouse_down(e.x + 1.0, e.baseline - 7.0, false);
        break;
      }
    }
    PositionPainter menu;
    target.draw(menu);
    for (const auto& e : menu.entries) {
      if (e.text == item) {
        target.mouse_down(e.x + 1.0, e.baseline - 5.0, false);
        return true;
      }
    }
    return false;
  };
  check(click_menu(cpp_ws, "生成", "新增 C++ 配置…"), "点击生成→新增 C++ 配置");
  const core::LaunchLoadResult cpp_single_doc = core::load_launch_config(cpp_single.string());
  check(cpp_single_doc.ok && cpp_single_doc.configs.size() == 1 &&
            cpp_single_doc.configs[0].is_cpp() && cpp_single_doc.configs[0].target == "demo" &&
            cpp_single_doc.configs[0].name != "(gdb) 启动",
        "新增 C++ 配置只写入一条 C++ 配置，不复活旧模板也不夹带 Python 配置");

  // 生成 → 新增 Python 配置：同理只新增一条 Python 配置，不夹带 C++。
  const fs::path py_single = root / "run-menu-single-py";
  write_file(py_single / "main.py", "print('py')\n");
  write_file(py_single / ".quanta" / "launch.json", "");
  ui::Workspace py_ws(ui::Theme{});
  py_ws.set_metrics(8, 16, 20, 15);
  py_ws.resize(1280, 860);
  py_ws.open_folder(py_single.string());
  py_ws.open_path((py_single / "main.py").string());
  check(click_menu(py_ws, "生成", "新增 Python 配置…"), "点击生成→新增 Python 配置");
  const core::LaunchLoadResult py_single_doc = core::load_launch_config(py_single.string());
  check(py_single_doc.ok && py_single_doc.configs.size() == 1 &&
            py_single_doc.configs[0].is_python() &&
            py_single_doc.configs[0].program.find("main.py") != std::string::npos,
        "新增 Python 配置只写入一条 Python 配置，不夹带 C++ 配置");
}

void test_top_menu_hover_switch(const fs::path& root) {
  ui::Workspace workspace(ui::Theme{});
  workspace.set_metrics(8, 16, 20, 15);
  workspace.resize(1280, 860);
  const auto title_pos = [&](const std::string& label) {
    PositionPainter painter;
    workspace.draw(painter);
    for (const auto& entry : painter.entries) {
      if (entry.text == label && entry.baseline < 30.0)
        return std::pair<double, double>{
            entry.x + 2.0,
            entry.baseline - painter.ascent() + painter.line_height() / 2.0};
    }
    return std::pair<double, double>{-1.0, -1.0};
  };
  const auto shown = [&](std::string_view needle) {
    PositionPainter painter;
    workspace.draw(painter);
    return std::any_of(painter.entries.begin(), painter.entries.end(), [&](const auto& entry) {
      return entry.text.find(needle) != std::string::npos;
    });
  };
  ui::KeyEvent escape;
  escape.key = ui::Key::Escape;

  // 欢迎页（没有打开标签）也必须支持：点开一个菜单后，鼠标横移到别的标题自动切换。
  const auto file_title = title_pos("文件");
  const auto build_title = title_pos("生成");
  check(file_title.first >= 0 && build_title.first > file_title.first,
        "欢迎页菜单栏能定位文件与生成菜单标题");
  workspace.mouse_down(file_title.first, file_title.second, false);
  check(shown("打开最近的文件…") && !shown("构建项目"), "欢迎页点击文件菜单展开文件菜单");
  workspace.mouse_move(build_title.first, build_title.second);
  check(shown("构建项目") && shown("新增 C++ 配置…") && !shown("打开最近的文件…"),
        "欢迎页菜单展开时横移悬停自动切到生成菜单");
  workspace.mouse_move(file_title.first, file_title.second);
  check(shown("打开最近的文件…") && !shown("构建项目"),
        "菜单展开时横移悬停可切回上一个菜单");
  workspace.key(escape);

  // 打开文件后的普通编辑态同样回归验证。
  const fs::path file = root / "menu-hover.cpp";
  write_file(file, "int main() { return 0; }\n");
  workspace.open_path(file.string());
  const auto file_title2 = title_pos("文件");
  const auto build_title2 = title_pos("生成");
  workspace.mouse_down(file_title2.first, file_title2.second, false);
  workspace.mouse_move(build_title2.first, build_title2.second);
  check(shown("构建项目") && !shown("打开最近的文件…"),
        "打开文件后菜单展开横移悬停同样自动切换");
  workspace.key(escape);
}

void test_debug_stop_menu(const fs::path& root) {
  const fs::path project = root / "debug-stop-menu";
  const fs::path source = project / "main.cpp";
  const fs::path target = project / "main.exe";
  write_file(source, "int main() { return 0; }\n");
  write_file(target, "test target\n");
  std::error_code time_ec;
  fs::last_write_time(target, fs::last_write_time(source) + std::chrono::seconds(2), time_ec);
  write_file(project / ".vscode" / "launch.json", R"({
    "configurations":[{"type":"cppdbg","program":"${workspaceFolder}/main.exe"}]
  })");
  core::DapClient dap;
  dap.attach(std::make_unique<ScriptedTransport>());
  ui::Workspace workspace(ui::Theme{});
  workspace.set_dap_client(&dap);
  workspace.set_metrics(8, 16, 20, 15);
  workspace.resize(1280, 860);
  workspace.open_path(source.string());
  ui::KeyEvent start;
  start.key = ui::Key::F5;
  workspace.key(start);
  const auto click = [&](const std::string& label, bool title = false) {
    PositionPainter painter;
    workspace.draw(painter);
    for (const auto& entry : painter.entries) {
      if (entry.text != label || (title && entry.baseline >= 30)) continue;
      workspace.mouse_down(entry.x + 1,
                           entry.baseline - painter.ascent() + painter.line_height() / 2, false);
      return true;
    }
    return false;
  };
  check(workspace.debugging() && dap.running() && click("运行", true) && click("停止调试") &&
            !workspace.debugging() && !dap.running(),
        "顶部运行菜单的停止调试会终止当前 DAP 调试会话");
  dap.stop();
}

void test_debug_evaluation_reset(const fs::path& root) {
  const fs::path source = root / "debug-evaluation.py";
  write_file(source, "value = 42\n");
  core::DapClient dap;
  dap.attach(std::make_unique<ScriptedTransport>());
  ui::Workspace workspace(ui::Theme{});
  workspace.set_dap_client(&dap);
  workspace.set_metrics(8, 16, 20, 15);
  workspace.resize(1280, 860);
  workspace.open_path(source.string());
  ui::KeyEvent start;
  start.key = ui::Key::F5;
  ui::KeyEvent enter;
  enter.key = ui::Key::Enter;
  auto add_watch = [&](const std::string& expr) {
    workspace.add_watch();
    workspace.text(expr);
    workspace.key(enter);
  };
  workspace.key(start);
  add_watch("old");
  workspace.debug_stop();
  workspace.key(start);
  add_watch("new-long");
  workspace.debug_show_value("42");
  PositionPainter painter;
  workspace.draw(painter);
  auto value_after = [&](const std::string& expr) {
    for (size_t i = 0; i + 1 < painter.entries.size(); ++i)
      if (painter.entries[i].text == expr) return painter.entries[i + 1].text;
    return std::string();
  };
  check(value_after("old") == "= …" && value_after("new-long") == "= 42",
        "停止调试后迟到求值不会写入下一次会话的旧监视表达式");
  dap.stop();
}

void test_workspace_exception_filters_scripted(const fs::path& root) {
  const auto run_mapped = [&](const std::string& name,
                              const std::string& filters_json,
                              const std::string& first_id,
                              const std::string& first_label,
                              const std::vector<std::string>& expected_single,
                              const std::vector<std::string>& expected_both) {
    const fs::path source = root / ("exception-filter-" + name + ".py");
    write_file(source, "value = 1\n");
    auto transport = std::make_unique<ScriptedTransport>();
    ScriptedTransport* scripted = transport.get();
    core::DapClient dap;
    dap.attach(std::move(transport));
    ui::Workspace workspace(ui::Theme{});
    workspace.set_dap_client(&dap);
    workspace.set_metrics(8, 16, 20, 15);
    workspace.resize(1280, 860);
    workspace.open_path(source.string());
    ui::KeyEvent start;
    start.key = ui::Key::F5;
    workspace.key(start);
    scripted->incoming +=
        dap_frame(dap_response(1, "initialize",
                               "{\"exceptionBreakpointFilters\":" + filters_json + "}"));
    dap.pump();
    check(scripted->outgoing.find("\"launch\"") != std::string::npos,
          (name + "：initialize 响应处理后继续发出 launch").c_str());
    check(!dap.exception_filters().empty() &&
              dap.supports_exception_filter(expected_both.front()) &&
              dap.exception_filters().front().id == first_id &&
              dap.exception_filters().front().label == first_label,
          (name + "：解析 initialize 声明的异常断点过滤器 id/label").c_str());
    scripted->outgoing.clear();

    workspace.toggle_exception_breakpoints(0);
    auto requests = dap_requests(scripted->outgoing);
    const ScriptedDapRequest* exc = last_dap_request(requests, "setExceptionBreakpoints");
    check(exc && dap_filters(*exc) == expected_single,
          (name + "：未捕获异常断点发送适配器支持的单个 filter").c_str());
    scripted->outgoing.clear();

    workspace.toggle_exception_breakpoints(1);
    requests = dap_requests(scripted->outgoing);
    exc = last_dap_request(requests, "setExceptionBreakpoints");
    check(exc && dap_filters(*exc) == expected_both,
          (name + "：未捕获+已捕获发送精确的适配器 filter 列表").c_str());
    scripted->outgoing.clear();

    workspace.debug_on_ready();
    requests = dap_requests(scripted->outgoing);
    exc = last_dap_request(requests, "setExceptionBreakpoints");
    check(exc && dap_filters(*exc) == expected_both,
          (name + "：debug_on_ready 与切换入口发送同一组 filter").c_str());
    dap.stop();
  };
  run_mapped("debugpy",
             R"([{"filter":"raised","label":"Raised Exceptions","default":false},)"
             R"({"filter":"uncaught","label":"Uncaught Exceptions","default":true},)"
             R"({"filter":"userUnhandled","label":"User Uncaught Exceptions","default":false}])",
             "raised", "Raised Exceptions",
             {"uncaught"}, {"uncaught", "raised"});
  run_mapped("gdb",
             R"([{"filter":"assert","label":"Assert"},{"filter":"exception","label":"Exception"},)"
             R"({"filter":"throw","label":"Throw"},{"filter":"rethrow","label":"Rethrow"},)"
             R"({"filter":"catch","label":"Catch"}])",
             "assert", "Assert",
             {"throw"}, {"throw", "catch"});

  const fs::path source = root / "exception-filter-unsupported.py";
  write_file(source, "value = 1\n");
  auto transport = std::make_unique<ScriptedTransport>();
  ScriptedTransport* scripted = transport.get();
  core::DapClient dap;
  dap.attach(std::move(transport));
  ui::Workspace workspace(ui::Theme{});
  workspace.set_dap_client(&dap);
  workspace.set_metrics(8, 16, 20, 15);
  workspace.resize(1280, 860);
  workspace.open_path(source.string());
  ui::KeyEvent start;
  start.key = ui::Key::F5;
  workspace.key(start);
  scripted->incoming += dap_frame(dap_response(1, "initialize", "{}"));
  dap.pump();
  check(!dap.supports_exception_filter("uncaught"),
        "未声明过滤器的适配器不会凭空支持 uncaught");
  scripted->outgoing.clear();
  workspace.toggle_exception_breakpoints(0);
  auto requests = dap_requests(scripted->outgoing);
  const ScriptedDapRequest* exc = last_dap_request(requests, "setExceptionBreakpoints");
  check(exc && dap_filters(*exc).empty() &&
            scripted->outgoing.find("uncaught") == std::string::npos &&
            scripted->outgoing.find("caught") == std::string::npos,
        "适配器未声明过滤器时只发空列表，不发送非法名字");
  PositionPainter painter;
  workspace.draw(painter);
  const bool warned = std::any_of(painter.entries.begin(), painter.entries.end(),
                                  [](const PositionPainter::Entry& entry) {
                                    const std::string needle =
                                        "当前调试适配器未声明异常断点过滤器";
                                    return entry.text.find(needle) != std::string::npos;
                                  });
  check(warned, "适配器未声明过滤器时输出面板有可见提示");
  dap.stop();

  {
    const fs::path source = root / "exception-filter-before-init.py";
    write_file(source, "value = 1\n");
    auto pending_transport = std::make_unique<ScriptedTransport>();
    ScriptedTransport* pending_scripted = pending_transport.get();
    core::DapClient pending_dap;
    pending_dap.attach(std::move(pending_transport));
    ui::Workspace pending_workspace(ui::Theme{});
    pending_workspace.set_dap_client(&pending_dap);
    pending_workspace.set_metrics(8, 16, 20, 15);
    pending_workspace.resize(1280, 860);
    pending_workspace.open_path(source.string());
    ui::KeyEvent start;
    start.key = ui::Key::F5;
    pending_workspace.key(start);
    pending_workspace.toggle_exception_breakpoints(0);
    auto pending_requests = dap_requests(pending_scripted->outgoing);
    PositionPainter pending_painter;
    pending_workspace.draw(pending_painter);
    const bool false_warning = std::any_of(
        pending_painter.entries.begin(), pending_painter.entries.end(),
        [](const PositionPainter::Entry& entry) {
          return entry.text.find("未声明异常断点过滤器") != std::string::npos;
        });
    check(last_dap_request(pending_requests, "setExceptionBreakpoints") == nullptr &&
              !false_warning,
          "initialize 未完成时不发 setExceptionBreakpoints 也不误报不支持");
    pending_scripted->incoming += dap_frame(dap_response(
        1, "initialize",
        "{\"exceptionBreakpointFilters\":[{\"filter\":\"uncaught\",\"label\":\"Uncaught\"}]}"));
    pending_dap.pump();
    pending_scripted->outgoing.clear();
    pending_workspace.debug_on_ready();
    pending_requests = dap_requests(pending_scripted->outgoing);
    const ScriptedDapRequest* ready_exc =
        last_dap_request(pending_requests, "setExceptionBreakpoints");
    check(ready_exc && dap_filters(*ready_exc) == std::vector<std::string>{"uncaught"},
          "initialize 完成后按已勾选状态补发有效异常过滤器");
    pending_dap.stop();
  }

  {
    const fs::path source = root / "exception-filter-declared-unsupported.py";
    write_file(source, "value = 1\n");
    auto unsupported_transport = std::make_unique<ScriptedTransport>();
    ScriptedTransport* unsupported_scripted = unsupported_transport.get();
    core::DapClient unsupported_dap;
    unsupported_dap.attach(std::move(unsupported_transport));
    ui::Workspace unsupported_workspace(ui::Theme{});
    unsupported_workspace.set_dap_client(&unsupported_dap);
    unsupported_workspace.set_metrics(8, 16, 20, 15);
    unsupported_workspace.resize(1280, 860);
    unsupported_workspace.open_path(source.string());
    ui::KeyEvent start;
    start.key = ui::Key::F5;
    unsupported_workspace.key(start);
    unsupported_scripted->incoming += dap_frame(dap_response(
        1, "initialize",
        "{\"exceptionBreakpointFilters\":[{\"filter\":\"assert\",\"label\":\"Assert\"}]}"));
    unsupported_dap.pump();
    unsupported_scripted->outgoing.clear();
    unsupported_workspace.toggle_exception_breakpoints(0);
    auto unsupported_requests = dap_requests(unsupported_scripted->outgoing);
    const ScriptedDapRequest* unsupported_exc =
        last_dap_request(unsupported_requests, "setExceptionBreakpoints");
    PositionPainter unsupported_painter;
    unsupported_workspace.draw(unsupported_painter);
    const bool unsupported_warned = std::any_of(
        unsupported_painter.entries.begin(), unsupported_painter.entries.end(),
        [](const PositionPainter::Entry& entry) {
          return entry.text.find("未声明受支持的异常过滤器") != std::string::npos;
        });
    check(unsupported_exc && dap_filters(*unsupported_exc).empty() && unsupported_warned,
          "声明存在但映射为空时发空列表并提示未声明受支持的异常过滤器");
    unsupported_dap.stop();
  }
}

void test_workspace_frame_switch_scripted(const fs::path& root) {
  const fs::path source = root / "frame-switch-main.py";
  const fs::path inner_source = root / "inner-frame.py";
  const fs::path outer_source = root / "outer-frame.py";
  const std::string inner_text = "inner-line-1\ninner-line-2\ninner-line-3\n";
  const std::string outer_text = "outer-line-1\nouter-line-2\nouter-line-3\n";
  write_file(source, "value = 1\n");
  write_file(inner_source, inner_text);
  write_file(outer_source, outer_text);
  const std::string inner_path =
      core::from_path(fs::absolute(inner_source).lexically_normal());
  const std::string outer_path =
      core::from_path(fs::absolute(outer_source).lexically_normal());

  auto transport = std::make_unique<ScriptedTransport>();
  ScriptedTransport* scripted = transport.get();
  core::DapClient dap;
  dap.attach(std::move(transport));
  ui::Workspace workspace(ui::Theme{});
  workspace.set_dap_client(&dap);
  workspace.set_metrics(8, 16, 20, 15);
  workspace.resize(1280, 860);
  bool terminated = false;
  dap.on_ready = [&] { workspace.debug_on_ready(); };
  dap.on_stopped = [&](const std::string&, int, const std::string& reason) {
    workspace.debug_on_stopped(reason);
  };
  dap.on_stack = [&](const std::vector<core::DapFrame>& frames) {
    workspace.debug_on_stack(frames);
  };
  dap.on_variables = [&](const std::vector<core::DapVar>& vars) {
    workspace.debug_on_variables(vars);
  };
  dap.on_evaluate = [&](const std::string& value) { workspace.debug_show_value(value); };
  dap.on_continued = [&] { workspace.debug_on_continued(); };
  dap.on_terminated = [&] {
    terminated = true;
    workspace.debug_on_terminated();
  };
  dap.on_output = [&](const std::string& text) { workspace.debug_output(text); };
  dap.on_log = [&](const std::string& text) { workspace.debug_log(text); };

  workspace.open_path(source.string());
  workspace.add_watch();
  workspace.text("value");
  ui::KeyEvent enter;
  enter.key = ui::Key::Enter;
  workspace.key(enter);
  ui::KeyEvent start;
  start.key = ui::Key::F5;
  workspace.key(start);
  scripted->incoming +=
      dap_frame(dap_response(1, "initialize", "{\"exceptionBreakpointFilters\":[]}"));
  dap.pump();
  scripted->outgoing.clear();

  scripted->incoming +=
      dap_frame(dap_event("stopped", "{\"reason\":\"breakpoint\",\"threadId\":1}"));
  dap.pump();
  auto requests = dap_requests(scripted->outgoing);
  const ScriptedDapRequest* stack_request = last_dap_request(requests, "stackTrace");
  check(stack_request != nullptr, "脚本化 DAP：stopped 后请求 stackTrace");
  if (!stack_request) {
    dap.stop();
    return;
  }
  const int stack_seq = stack_request->seq;
  scripted->outgoing.clear();

  core::Json stack_body = core::Json::object();
  core::Json frames = core::Json::array();
  auto make_frame = [](int id, const std::string& name, const std::string& path, int line) {
    core::Json frame = core::Json::object();
    frame.set("id", core::Json(id));
    frame.set("name", core::Json(name));
    core::Json src = core::Json::object();
    src.set("path", core::Json(path));
    frame.set("source", std::move(src));
    frame.set("line", core::Json(line));
    return frame;
  };
  frames.push(make_frame(10, "inner", inner_path, 2));
  frames.push(make_frame(20, "outer", outer_path, 3));
  frames.push(make_frame(30, "native", "", 0));
  stack_body.set("stackFrames", std::move(frames));
  scripted->incoming += dap_frame(dap_response(stack_seq, "stackTrace", stack_body.dump()));
  dap.pump();
  requests = dap_requests(scripted->outgoing);
  const ScriptedDapRequest* eval_inner = last_dap_request(requests, "evaluate");
  const ScriptedDapRequest* scopes_inner = last_dap_request(requests, "scopes");
  check(eval_inner && eval_inner->arguments.find("frameId") &&
            static_cast<int>(eval_inner->arguments.find("frameId")->number()) == 10,
        "停住后默认在栈顶帧 10 求值监视");
  check(scopes_inner && scopes_inner->arguments.find("frameId") &&
            static_cast<int>(scopes_inner->arguments.find("frameId")->number()) == 10,
        "停住后默认请求栈顶帧 10 的作用域");
  if (!eval_inner || !scopes_inner) {
    dap.stop();
    return;
  }
  const int eval_inner_seq = eval_inner->seq;
  const int scopes_inner_seq = scopes_inner->seq;
  scripted->outgoing.clear();
  check(workspace.title().find("inner-frame.py") != std::string::npos &&
            workspace.caret_offset() == inner_text.find("inner-line-2"),
        "首帧停留时编辑器跳到 inner 帧位置");

  scripted->incoming +=
      dap_frame(dap_response(scopes_inner_seq, "scopes",
                             "{\"scopes\":[{\"name\":\"Local\",\"variablesReference\":101}]}"));
  dap.pump();
  requests = dap_requests(scripted->outgoing);
  const ScriptedDapRequest* vars_inner = last_dap_request(requests, "variables");
  check(vars_inner != nullptr, "首帧 scopes 后请求 variables");
  if (!vars_inner) {
    dap.stop();
    return;
  }
  const int vars_inner_seq = vars_inner->seq;
  scripted->outgoing.clear();

  // 切到父帧 20；旧帧 variables/evaluate 仍在途，稍后回包验证被代次丢弃。
  workspace.debug_goto_frame(1);
  requests = dap_requests(scripted->outgoing);
  const ScriptedDapRequest* iter_scopes = last_dap_request(requests, "scopes");
  const ScriptedDapRequest* iter_eval = last_dap_request(requests, "evaluate");
  check(iter_scopes && iter_scopes->arguments.find("frameId") &&
            static_cast<int>(iter_scopes->arguments.find("frameId")->number()) == 20,
        "切到第 2 帧后发出 frameId=20 的 scopes 请求");
  check(iter_eval && iter_eval->arguments.find("frameId") &&
            static_cast<int>(iter_eval->arguments.find("frameId")->number()) == 20,
        "切到第 2 帧后 evaluate 请求使用 frameId=20");
  if (!iter_scopes || !iter_eval) {
    dap.stop();
    return;
  }
  const int scopes_outer_seq = iter_scopes->seq;
  const int eval_outer_seq = iter_eval->seq;
  scripted->outgoing.clear();
  check(workspace.debug_variables().empty() && workspace.debug_watch_value("value").empty(),
        "切帧时清空旧变量与旧监视值");
  check(workspace.title().find("outer-frame.py") != std::string::npos &&
            workspace.caret_offset() == outer_text.find("outer-line-3"),
        "切到第 2 帧时编辑器跳到 outer 帧的 path/line");

  scripted->incoming +=
      dap_frame(dap_response(vars_inner_seq, "variables",
                             "{\"variables\":[{\"name\":\"value\",\"value\":\"INNER_STALE\","
                             "\"type\":\"int\"}]}"));
  dap.pump();
  scripted->incoming +=
      dap_frame(dap_response(eval_inner_seq, "evaluate", "{\"result\":\"INNER_STALE\"}"));
  dap.pump();
  check(workspace.debug_variables().empty() &&
            workspace.debug_watch_value("value") != "INNER_STALE",
        "旧帧晚到的 variables/evaluate 响应被丢弃");

  scripted->incoming +=
      dap_frame(dap_response(scopes_outer_seq, "scopes",
                             "{\"scopes\":[{\"name\":\"Local\",\"variablesReference\":202}]}"));
  dap.pump();
  requests = dap_requests(scripted->outgoing);
  const ScriptedDapRequest* vars_outer = last_dap_request(requests, "variables");
  check(vars_outer != nullptr, "父帧 scopes 后请求 variables");
  if (!vars_outer) {
    dap.stop();
    return;
  }
  const int vars_outer_seq = vars_outer->seq;
  scripted->outgoing.clear();
  scripted->incoming += dap_frame(dap_response(
      vars_outer_seq, "variables",
      "{\"variables\":[{\"name\":\"value\",\"value\":\"42\",\"type\":\"int\"},"
      "{\"name\":\"marker\",\"value\":\"OUTER_MARK\",\"type\":\"str\"}]}"));
  dap.pump();
  scripted->incoming +=
      dap_frame(dap_response(eval_outer_seq, "evaluate", "{\"result\":\"42\"}"));
  dap.pump();
  bool outer_vars_ok = false;
  for (const core::DapVar& var : workspace.debug_variables())
    if (var.name == "marker" && var.value == "OUTER_MARK") outer_vars_ok = true;
  check(outer_vars_ok, "父帧变量显示 outer 的值");
  check(workspace.debug_watch_value("value") == "42", "父帧监视显示 outer 的值");
  PositionPainter painter;
  workspace.draw(painter);
  bool saw_marker = false;
  bool saw_watch = false;
  bool saw_stale = false;
  for (const PositionPainter::Entry& entry : painter.entries) {
    if (entry.text.find("OUTER_MARK") != std::string::npos) saw_marker = true;
    if (entry.text == "= 42") saw_watch = true;
    if (entry.text.find("INNER_STALE") != std::string::npos) saw_stale = true;
  }
  check(saw_marker && saw_watch && !saw_stale,
        "调试面板实际渲染父帧变量与监视值且不含旧帧值");

  // 继续请求后再次 stop：即使旧父帧值还挂在界面上，新 stop 必须先清空再等栈响应。
  workspace.debug_start_or_continue();
  requests = dap_requests(scripted->outgoing);
  check(last_dap_request(requests, "continue") != nullptr, "切帧后可以继续执行");
  scripted->outgoing.clear();
  scripted->incoming +=
      dap_frame(dap_event("stopped", "{\"reason\":\"breakpoint\",\"threadId\":1}"));
  dap.pump();
  requests = dap_requests(scripted->outgoing);
  stack_request = last_dap_request(requests, "stackTrace");
  check(stack_request != nullptr, "第二次 stop 重新请求调用栈");
  check(workspace.debug_variables().empty() && workspace.debug_watch_value("value").empty(),
        "第二次 stop 在栈响应前清空旧父帧的变量与监视值");
  if (!stack_request) {
    dap.stop();
    return;
  }
  const int second_stack_seq = stack_request->seq;
  scripted->outgoing.clear();
  scripted->incoming +=
      dap_frame(dap_response(second_stack_seq, "stackTrace", stack_body.dump()));
  dap.pump();
  requests = dap_requests(scripted->outgoing);
  const ScriptedDapRequest* eval_new_stop = last_dap_request(requests, "evaluate");
  const ScriptedDapRequest* scopes_new_stop = last_dap_request(requests, "scopes");
  check(eval_new_stop && eval_new_stop->arguments.find("frameId") &&
            static_cast<int>(eval_new_stop->arguments.find("frameId")->number()) == 10 &&
            scopes_new_stop && scopes_new_stop->arguments.find("frameId") &&
            static_cast<int>(scopes_new_stop->arguments.find("frameId")->number()) == 10,
        "新 stop 恢复栈顶帧 10 的变量与求值上下文");
  if (!eval_new_stop || !scopes_new_stop) {
    dap.stop();
    return;
  }
  const int eval_new_seq = eval_new_stop->seq;
  const int scopes_new_seq = scopes_new_stop->seq;
  scripted->outgoing.clear();
  scripted->incoming +=
      dap_frame(dap_response(scopes_new_seq, "scopes",
                             "{\"scopes\":[{\"name\":\"Local\",\"variablesReference\":303}]}"));
  dap.pump();
  requests = dap_requests(scripted->outgoing);
  const ScriptedDapRequest* vars_new = last_dap_request(requests, "variables");
  check(vars_new != nullptr, "新 stop 的栈顶 scopes 后请求新变量");
  if (!vars_new) {
    dap.stop();
    return;
  }
  const int vars_new_seq = vars_new->seq;
  scripted->outgoing.clear();
  scripted->incoming += dap_frame(dap_response(
      vars_new_seq, "variables",
      "{\"variables\":[{\"name\":\"value\",\"value\":\"7\",\"type\":\"int\"}]}"));
  dap.pump();
  scripted->incoming += dap_frame(dap_response(eval_new_seq, "evaluate", "{\"result\":\"7\"}"));
  dap.pump();
  check(workspace.debug_variables().size() == 1 &&
            workspace.debug_variables().front().value == "7" &&
            workspace.debug_watch_value("value") == "7",
        "新 stop 的栈顶变量与监视值刷新为新帧值");

  // 无源帧：切换后清 debug_row_；变量到达时不得写错行内联值。
  scripted->outgoing.clear();
  workspace.debug_goto_frame(2);
  requests = dap_requests(scripted->outgoing);
  const ScriptedDapRequest* scopes_nosrc = last_dap_request(requests, "scopes");
  const ScriptedDapRequest* eval_nosrc = last_dap_request(requests, "evaluate");
  check(scopes_nosrc && scopes_nosrc->arguments.find("frameId") &&
            static_cast<int>(scopes_nosrc->arguments.find("frameId")->number()) == 30 &&
            eval_nosrc && eval_nosrc->arguments.find("frameId") &&
            static_cast<int>(eval_nosrc->arguments.find("frameId")->number()) == 30,
        "切到无源帧仍发出该帧 scopes/evaluate");
  check(workspace.debug_row() == -1, "切到无源帧清空 debug_row_");
  if (!scopes_nosrc || !eval_nosrc) {
    dap.stop();
    return;
  }
  const int scopes_nosrc_seq = scopes_nosrc->seq;
  const int eval_nosrc_seq = eval_nosrc->seq;
  scripted->outgoing.clear();
  scripted->incoming += dap_frame(dap_response(
      scopes_nosrc_seq, "scopes",
      "{\"scopes\":[{\"name\":\"Local\",\"variablesReference\":404}]}"));
  dap.pump();
  requests = dap_requests(scripted->outgoing);
  const ScriptedDapRequest* vars_nosrc = last_dap_request(requests, "variables");
  if (!vars_nosrc) {
    dap.stop();
    return;
  }
  const int vars_nosrc_seq = vars_nosrc->seq;
  scripted->outgoing.clear();
  scripted->incoming += dap_frame(dap_response(
      vars_nosrc_seq, "variables",
      "{\"variables\":[{\"name\":\"value\",\"value\":\"99\",\"type\":\"int\"}]}"));
  dap.pump();
  scripted->incoming +=
      dap_frame(dap_response(eval_nosrc_seq, "evaluate", "{\"result\":\"99\"}"));
  dap.pump();
  check(workspace.debug_row() == -1 && workspace.debug_watch_value("value") == "99",
        "无源帧变量/监视更新但不设置调试行");
  PositionPainter nosrc_painter;
  workspace.draw(nosrc_painter);
  bool wrong_inline = false;
  bool old_inline = false;
  for (const PositionPainter::Entry& entry : nosrc_painter.entries) {
    if (entry.text.find("value = 99") != std::string::npos) wrong_inline = true;
    if (entry.text.find("value = 42, marker = OUTER_MARK") != std::string::npos)
      old_inline = true;
  }
  check(!wrong_inline && !old_inline, "无源帧不写错内联值且旧帧内联值已清除");

  // continued 清空帧/变量/监视值，运行中点击旧帧不再发 scopes/evaluate。
  workspace.debug_start_or_continue();
  requests = dap_requests(scripted->outgoing);
  check(last_dap_request(requests, "continue") != nullptr, "无源帧暂停时可以继续执行");
  scripted->outgoing.clear();
  scripted->incoming += dap_frame(dap_event("continued"));
  dap.pump();
  check(workspace.debug_variables().empty() && workspace.debug_watch_value("value").empty(),
        "continued 清空上一帧的变量与监视值");
  scripted->outgoing.clear();
  workspace.debug_goto_frame(0);
  requests = dap_requests(scripted->outgoing);
  check(last_dap_request(requests, "scopes") == nullptr &&
            last_dap_request(requests, "evaluate") == nullptr,
        "运行中点击旧帧不再发出 scopes/evaluate");
  scripted->incoming += dap_frame(dap_event("terminated"));
  dap.pump();
  check(terminated && !workspace.debugging(), "terminated 清理调试会话状态");
  dap.stop();
}

void test_terminal_tab_clicks() {
  ui::Workspace workspace(ui::Theme{});
  workspace.set_metrics(8, 16, 20, 15);
  workspace.resize(1280, 860);
  ui::KeyEvent terminal;
  terminal.ctrl = true;
  terminal.code = '`';
  workspace.key(terminal);
  const auto click_title = [&](const std::string& label) {
    PositionPainter painter;
    workspace.draw(painter);
    for (const auto& entry : painter.entries) {
      if (entry.text != label || entry.baseline >= 30) continue;
      workspace.mouse_down(entry.x + 1,
                           entry.baseline - painter.ascent() + painter.line_height() / 2, false);
      return true;
    }
    return false;
  };
  const auto click = [&](const std::string& label) {
    PositionPainter painter;
    workspace.draw(painter);
    for (auto it = painter.entries.rbegin(); it != painter.entries.rend(); ++it) {
      if (it->text != label) continue;
      workspace.mouse_down(it->x + 1,
                           it->baseline - painter.ascent() + painter.line_height() / 2, false);
      return true;
    }
    return false;
  };
  const auto bottom = [&](const std::string& label, bool right = false) {
    PositionPainter painter;
    workspace.draw(painter);
    for (const auto& entry : painter.entries) {
      if (entry.text != label || entry.baseline < 86) continue;
      const double x = entry.x + 1;
      const double y = entry.baseline - painter.ascent() + painter.line_height() / 2;
      if (right)
        workspace.right_click(x, y);
      else
        workspace.mouse_down(x, y, false);
      return true;
    }
    return false;
  };
  const auto shown = [&](std::string_view needle) {
    PositionPainter painter;
    workspace.draw(painter);
    return std::any_of(painter.entries.begin(), painter.entries.end(), [&](const auto& entry) {
      return entry.text.find(needle) != std::string::npos;
    });
  };
  for (int i = 0; i < 2; ++i) {
    check(click_title("终端") && click("新建终端"), "顶部菜单新增终端用于标签测试");
  }
  workspace.term_feed(0, "FIRST_TERMINAL\r\n");
  workspace.term_feed(1, "SECOND_TERMINAL\r\n");
  workspace.term_feed(2, "THIRD_TERMINAL\r\n");
  check(bottom("终端 2") && shown("SECOND_TERMINAL") && !shown("THIRD_TERMINAL"),
        "点击终端标签切换输出");
  check(click_title("终端") && click("拆分终端") && shown("SECOND_TERMINAL") &&
            shown("THIRD_TERMINAL"),
        "终端拆分同时显示两个标签");
  check(click_title("终端") && click("拆分终端") && !shown("THIRD_TERMINAL"),
        "再次拆分命令恢复单终端视图");
  check(bottom("终端", true) && click("关闭终端") && shown("SECOND_TERMINAL") &&
            !shown("THIRD_TERMINAL"),
        "关闭左侧终端后仍保持原活动终端");
  check(bottom("终端", true) && click("关闭其它终端") && workspace.term_tab_count() == 1 &&
            shown("SECOND_TERMINAL"),
        "关闭其它终端保留当前输出");
  const int closed_id = workspace.term_tab_id(0);
  check(bottom("终端", true) && click("关闭终端") && !shown("SECOND_TERMINAL") &&
            workspace.term_tab_id(0) != closed_id,
        "关闭最后一个终端后收起面板并使旧 shell 失效");
  std::string start_dir;
  check(!workspace.term_wants_start(0, start_dir), "关闭最后终端不会立即启动新 shell");
  workspace.key(terminal);
  check(workspace.term_wants_start(0, start_dir) && start_dir == ".",
        "重新打开终端按需启动全新 shell");
}

void test_panel_wheel_scroll(const fs::path& root) {
  const fs::path file = root / "panel-scroll.cpp";
  write_file(file, "int main() { return 0; }\n");
  ui::Workspace ws(ui::Theme{});
  ws.set_metrics(8, 16, 20, 15);
  ws.resize(1280, 860);
  ws.open_path(file.string());
  for (int i = 0; i < 200; ++i) ws.debug_output("out-line-" + std::to_string(i) + "\n");
  const auto snapshot = [&] {
    PositionPainter p;
    ws.draw(p);
    return p.entries;
  };
  const auto output_lines = [](const std::vector<PositionPainter::Entry>& entries) {
    std::vector<std::string> lines;
    for (const auto& e : entries)
      if (e.text.rfind("out-line-", 0) == 0) lines.push_back(e.text);
    return lines;
  };
  const auto before = snapshot();
  const std::vector<std::string> before_out = output_lines(before);
  double code_y = -1;
  for (const auto& e : before)
    if (e.text == "main") code_y = e.baseline;
  double px = 0, py = 0;
  for (const auto& e : before)
    if (e.text.rfind("out-line-", 0) == 0) { px = e.x + 2; py = e.baseline; break; }
  check(!before_out.empty() && code_y > 0, "输出面板与编辑区同时可见");
  ws.scroll_at(px, py, -3);
  const auto after = snapshot();
  const std::vector<std::string> after_out = output_lines(after);
  double code_y_after = -1;
  for (const auto& e : after)
    if (e.text == "main") code_y_after = e.baseline;
  check(!after_out.empty() && after_out != before_out,
        "滚轮在输出面板上滚动输出内容");
  check(code_y_after == code_y, "滚轮在输出面板上不会顺带滚动后台编辑区");
  // 滚动条滑块可以按住拖：从底部拖到顶部应能看到第一行输出。
  ws.mouse_down(1274, 820, false);
  ws.mouse_move(1274, 660);
  ws.mouse_up(1274, 660);
  const auto dragged = snapshot();
  const std::vector<std::string> drag_out = output_lines(dragged);
  check(!drag_out.empty() && drag_out.front() == "out-line-0",
        "拖动输出面板滚动条滑块能滚到顶部第一行");
}

void test_modal_scroll_isolation(const fs::path& root) {
  const fs::path source = root / "modal-scroll.txt";
  std::string content;
  for (int i = 0; i < 200; ++i) content += "line-" + std::to_string(i) + "\n";
  write_file(source, content);
  ui::Workspace workspace(ui::Theme{});
  workspace.resize(1280, 860);
  workspace.open_path(source.string());
  workspace.scroll_at(600, 300, 10);
  std::this_thread::sleep_for(std::chrono::milliseconds(150));
  const auto visible_lines = [&] {
    PositionPainter painter;
    workspace.draw(painter);
    // Plain Text 现在也会把数字/符号拆成着色片段，按基线把编辑区里的片段拼回整行再比较。
    std::map<double, std::string> rows;
    for (const auto& entry : painter.entries)
      if (entry.x >= 350) rows[entry.baseline] += entry.text;
    std::vector<std::string> lines;
    for (const auto& [y, text] : rows)
      if (text.starts_with("line-")) lines.push_back(text);
    return lines;
  };
  ui::KeyEvent prompt;
  prompt.ctrl = true;
  prompt.code = 'g';
  workspace.key(prompt);
  const auto prompt_before = visible_lines();
  workspace.scroll_at(600, 300, 10);
  std::this_thread::sleep_for(std::chrono::milliseconds(150));
  check(!prompt_before.empty() && visible_lines() == prompt_before,
        "输入弹窗打开时滚轮不改变后台编辑器");
  ui::KeyEvent escape;
  escape.key = ui::Key::Escape;
  workspace.key(escape);

  ui::KeyEvent picker;
  picker.ctrl = true;
  picker.shift = true;
  picker.code = 'p';
  workspace.key(picker);
  const auto picker_before = visible_lines();
  workspace.scroll_at(600, 300, 10);
  std::this_thread::sleep_for(std::chrono::milliseconds(150));
  check(!picker_before.empty() && visible_lines() == picker_before,
        "命令面板打开时滚轮不改变后台编辑器");
  workspace.key(escape);
}

void test_modal_drag_isolation(const fs::path& root) {
  const fs::path project = root / "modal-drag";
  fs::create_directories(project);
  ui::Workspace workspace(ui::Theme{});
  workspace.set_metrics(8, 16, 20, 15);
  workspace.resize(1280, 860);
  workspace.open_folder(core::from_path(project));
  workspace.mouse_down(288, 400, false);
  workspace.mouse_move(340, 400);
  workspace.mouse_up(340, 400);
  core::Json saved = core::Json::parse(read_file(core::io_path(workspace.state_file_path())));
  const core::Json* initial_width = saved.find("sidebar_width");
  check(initial_width && initial_width->is_number() && initial_width->number() == 292,
        "侧栏分隔线在无弹窗时可正常拖动");
  ui::KeyEvent cmd;
  cmd.key = ui::Key::F1;
  workspace.key(cmd);
  workspace.mouse_down(340, 400, false);
  workspace.mouse_move(400, 400);
  workspace.mouse_up(400, 400);
  saved = core::Json::parse(read_file(core::io_path(workspace.state_file_path())));
  const core::Json* width = saved.find("sidebar_width");
  check(width && width->is_number() && width->number() == 292,
        "命令面板打开时拖动侧栏分隔线不改变后台布局");
  ui::KeyEvent escape;
  escape.key = ui::Key::Escape;
  workspace.key(escape);

  // 搜索页会抢输入焦点，但侧栏边界拖拽不能被它吃掉。
  ui::KeyEvent sidebar_search;
  sidebar_search.ctrl = true;
  sidebar_search.shift = true;
  sidebar_search.code = 'f';
  workspace.key(sidebar_search);
  workspace.mouse_down(340, 400, false);
  workspace.mouse_move(400, 400);
  workspace.mouse_up(400, 400);
  saved = core::Json::parse(read_file(core::io_path(workspace.state_file_path())));
  const core::Json* search_width = saved.find("sidebar_width");
  check(search_width && search_width->is_number() && search_width->number() == 352,
        "搜索页聚焦时仍然能拖侧栏宽度");

  // 打开 Diff 标签时侧栏边界仍可横向拖动。
  const fs::path diff_left = project / "diff_left.txt";
  const fs::path diff_right = project / "diff_right.txt";
  write_file(diff_left, "left\n");
  write_file(diff_right, "right\n");
  workspace.compare_files(core::from_path(diff_left), core::from_path(diff_right));
  workspace.mouse_down(407, 400, false);
  workspace.mouse_move(460, 400);
  workspace.mouse_up(460, 400);
  saved = core::Json::parse(read_file(core::io_path(workspace.state_file_path())));
  const core::Json* diff_width = saved.find("sidebar_width");
  check(diff_width && diff_width->is_number() && diff_width->number() == 412,
        "打开 Diff 标签时侧栏边界仍可横向拖动");
}

void test_tab_context_reveal(const fs::path& root) {
  const fs::path project = root / "tab-menu-dir";
  fs::create_directories(project);
  for (int i = 0; i < 60; ++i) {
    const std::string name = "f" + std::to_string(i) + ".txt";
    write_file(project / name, "x\n");
  }
  const fs::path source = project / "f55.txt";
  write_file(source, "int main() {}\n");
  ui::Workspace workspace(ui::Theme{});
  workspace.set_metrics(8, 16, 20, 15);
  workspace.resize(1280, 860);
  workspace.open_folder(project.string());
  workspace.open_path(source.string());
  PositionPainter painter;
  workspace.draw(painter);  // 先走一遍布局，标签框才有坐标
  const auto sidebar_has = [&](const std::string& name) {
    return std::any_of(painter.entries.begin(), painter.entries.end(), [&](const auto& entry) {
      return entry.text == name && entry.x < 240 && entry.baseline > 80;
    });
  };
  check(!sidebar_has("f55.txt"), "文件树深处文件初始不在可见区域内");
  painter.entries.clear();
  workspace.right_click(340, 45);
  workspace.draw(painter);
  const auto shown = [&](std::string_view needle) {
    return std::any_of(painter.entries.begin(), painter.entries.end(), [&](const auto& entry) {
      return entry.text.find(needle) != std::string::npos;
    });
  };

  check(shown("在文件管理器中显示") && shown("在文件树中定位"),
        "标签右键菜单能直接在文件管理器中显示");
  bool clicked = false;
  for (const auto& entry : painter.entries) {
    if (entry.text != "在文件树中定位") continue;
    const double cy = entry.baseline - painter.ascent() + painter.line_height() / 2;
    workspace.mouse_down(entry.x + 2, cy, false);
    workspace.mouse_up(entry.x + 2, cy);
    clicked = true;
    break;
  }
  PositionPainter after;
  workspace.draw(after);
  check(clicked &&
            std::any_of(after.entries.begin(), after.entries.end(), [](const auto& entry) {
              return entry.text == "f55.txt" && entry.x < 240 && entry.baseline > 80;
            }),
        "标签右键「在文件树中定位」会滚动并选中文件树里的目标文件");
}

void test_sidebar_scrollbar_vs_resize(const fs::path& root) {
  const fs::path project = root / "sidebar-scrollbar";
  fs::create_directories(project);
  for (int i = 0; i < 80; ++i) {
    write_file(project / ("item_" + std::to_string(i) + ".txt"), "x\n");
  }
  ui::Workspace workspace(ui::Theme{});
  workspace.set_metrics(8, 16, 20, 15);
  workspace.resize(1280, 860);
  workspace.open_folder(project.string());
  workspace.open_path((project / "item_0.txt").string());
  PositionPainter before;
  workspace.draw(before);
  const auto sidebar_names = [](const PositionPainter& p) {
    std::string out;
    for (const auto& e : p.entries)
      if (e.x < 280 && e.baseline > 80 && e.text.rfind("item_", 0) == 0) out += e.text + "|";
    return out;
  };
  double tab_x_before = -1;
  for (const auto& e : before.entries)
    if (e.text.find("item_0.txt") != std::string::npos && e.x >= 288 && e.baseline < 65)
      tab_x_before = e.x;
  const std::string names_before = sidebar_names(before);
  // 文件树滚动条在右边界内侧（editor_x - 17 .. editor_x - 4），不应触发侧栏横向拉伸。
  workspace.mouse_down(280, 150, false);
  workspace.mouse_move(340, 400);
  workspace.mouse_up(340, 400);
  PositionPainter after;
  workspace.draw(after);
  double tab_x_after = -1;
  for (const auto& e : after.entries)
    if (e.text.find("item_0.txt") != std::string::npos && e.x >= 288 && e.baseline < 65)
      tab_x_after = e.x;
  check(tab_x_before > 0 && tab_x_after == tab_x_before,
        "文件树右侧滚动条区域不再触发侧栏横向拉伸");
  check(!names_before.empty() && sidebar_names(after) != names_before,
        "按住文件树右侧滚动条可以上下拖动滚动文件树");
}


void test_markdown_preview_toggle_icon(const fs::path& root) {
  const fs::path project = root / "md-preview-toggle";
  fs::create_directories(project);
  const fs::path md = project / "README.md";
  std::string body = "# Preview Heading\n\n**bold text**\n\n| A | B |\n|---|---|\n| C | D |\n\n";
  for (int i = 0; i < 40; ++i) body += "row_" + std::to_string(i) + " text\n\n";
  write_file(md, body);
  const fs::path cpp = project / "plain.cpp";
  write_file(cpp, "int plain = 1;\n");
  ui::Workspace ws(ui::resolve_theme("Quanta Light"));
  ws.set_metrics(8, 16, 20, 15);
  ws.resize(1280, 860);
  ws.open_path(md.string());
  const auto has_text = [&](std::string_view needle) {
    PositionPainter p;
    ws.draw(p);
    return std::any_of(p.entries.begin(), p.entries.end(), [&](const auto& e) {
      return e.text.find(needle) != std::string::npos;
    });
  };
  check(!has_text("Ctrl+Shift+V 返回编辑"), "Markdown 文件初始为编辑态");
  // 右上角小图标：标签栏最右侧拆分按钮左侧（1280 - 8 - 24 - 6 - 24..）
  ws.mouse_down(1230, 47, false);
  ws.mouse_up(1230, 47);
  check(has_text("Ctrl+Shift+V 返回编辑") && has_text("Preview Heading"),
        "点击右上角图标进入 Markdown 预览");
  // 预览滚动条：与编辑器一致的 6px 宽热区，点击轨道滚到底部，再拖动滑块。
  ws.mouse_down(1274, 650, false);
  ws.mouse_up(1274, 650);
  PositionPainter p_scrolled;
  ws.draw(p_scrolled);
  const bool bold_after_scroll = std::any_of(p_scrolled.entries.begin(), p_scrolled.entries.end(),
                                             [](const auto& e) { return e.text == "bold"; });
  check(!bold_after_scroll, "点击 Markdown 预览滚动条轨道可滚动内容");
  ws.mouse_down(1274, 128, false);
  ws.mouse_up(1274, 128);
  PositionPainter p_top;
  ws.draw(p_top);
  const bool heading_back = std::any_of(p_top.entries.begin(), p_top.entries.end(),
                                        [](const auto& e) { return e.text == "Preview Heading"; });
  check(heading_back, "点击预览滚动条顶部可滚回开头");
  ws.mouse_down(1274, 135, false);
  ws.mouse_move(1274, 520);
  ws.mouse_up(1274, 520);
  PositionPainter p_dragged;
  ws.draw(p_dragged);
  const bool bold_after_drag = std::any_of(p_dragged.entries.begin(), p_dragged.entries.end(),
                                           [](const auto& e) { return e.text == "bold"; });
  check(!bold_after_drag, "拖动 Markdown 预览滚动条滑块可滚动内容");
  ws.mouse_down(1230, 47, false);
  ws.mouse_up(1230, 47);
  check(!has_text("Ctrl+Shift+V 返回编辑"), "再次点击右上角图标返回编辑");
  ws.open_path(cpp.string());
  ws.mouse_down(1230, 47, false);
  ws.mouse_up(1230, 47);
  check(!has_text("Ctrl+Shift+V 返回编辑"), "非 Markdown 文件不显示预览切换按钮");
}

void test_cmake_completion(const fs::path& root) {
  const fs::path project = root / "cmake-completion";
  fs::create_directories(project);
  write_file(project / "CMakeLists.txt", "cmake_minimum_required(VERSION 3.20)\n");
  ui::Workspace workspace(ui::Theme{});
  workspace.set_metrics(8, 16, 20, 15);
  workspace.resize(1280, 860);
  workspace.open_path((project / "CMakeLists.txt").string());
  workspace.text("add_ex");
  PositionPainter painter;
  workspace.draw(painter);
  const auto shown = [&painter](std::string_view needle) {
    return std::any_of(painter.entries.begin(), painter.entries.end(), [&](const auto& entry) {
      return entry.text.find(needle) != std::string::npos;
    });
  };
  check(shown("add_executable"), "输入 CMake 命令前缀时自动弹出内置补全");
  ui::KeyEvent space;
  space.ctrl = true;
  space.code = ' ';
  workspace.key(space);
  painter.entries.clear();
  workspace.draw(painter);
  check(shown("add_executable"), "Ctrl+Space 用内置词表补全 CMake 命令");
  check(!shown("target_link_libraries"), "补全按光标前的前缀过滤");
}

void test_modal_right_click_isolation(const fs::path& root) {
  const fs::path source = root / "modal-right.cpp";
  write_file(source, "int main() {}\n");
  ui::Workspace workspace(ui::Theme{});
  workspace.resize(1280, 860);
  workspace.open_path(source.string());
  const auto shown = [&](std::string_view needle) {
    PositionPainter painter;
    workspace.draw(painter);
    return std::any_of(painter.entries.begin(), painter.entries.end(), [&](const auto& entry) {
      return entry.text.find(needle) != std::string::npos;
    });
  };
  ui::KeyEvent prompt;
  prompt.ctrl = true;
  prompt.code = 'g';
  workspace.key(prompt);
  workspace.right_click(600, 200);
  check(shown("跳转到行") && !shown("转到声明"), "输入弹窗打开时右键不穿透到编辑器");
  ui::KeyEvent escape;
  escape.key = ui::Key::Escape;
  workspace.key(escape);
  check(!shown("转到声明"), "关闭输入弹窗后不残留编辑器右键菜单");

  ui::KeyEvent picker;
  picker.ctrl = true;
  picker.shift = true;
  picker.code = 'p';
  workspace.key(picker);
  workspace.right_click(60, 100);
  check(shown("命令") && !shown("新建文件夹"), "命令面板打开时右键不穿透到文件树");
  workspace.key(escape);
  check(!shown("新建文件夹"), "关闭命令面板后不残留文件树右键菜单");

  // 验证打开顶部菜单后在文件树上方悬停时，菜单底下的文件树行不会误亮起 hover 底色。
  const fs::path hover_file = root / "hover-check.txt";
  write_file(hover_file, "hello\n");
  workspace.open_folder(core::from_path(root));
  struct FillCapture : public PositionPainter {
    std::vector<ui::Rect> rounded_fills;
    void fill_rounded(ui::Rect r, double, ui::Color) override { rounded_fills.push_back(r); }
  };
  FillCapture p_open;
  workspace.draw(p_open);
  double file_x = 80, file_y = 100;
  for (const auto& e : p_open.entries) {
    if (e.text == "转到") {
      workspace.mouse_down(e.x + 2, 15, false);
    } else if (e.text == "hover-check.txt") {
      file_x = e.x;
      file_y = e.baseline - p_open.ascent() + p_open.line_height() / 2;
    }
  }
  workspace.mouse_move(file_x, file_y);
  FillCapture p_hover;
  workspace.draw(p_hover);
  const bool leaked_side_hover = std::any_of(
      p_hover.rounded_fills.begin(), p_hover.rounded_fills.end(), [&](const ui::Rect& r) {
        return r.x >= 48 && r.x < 288 && r.y <= file_y && r.bottom() >= file_y && r.h < 40;
      });
  check(!leaked_side_hover, "顶部下拉菜单展开时鼠标移动不会隔着菜单高亮底层文件树行");
  workspace.key(escape);

  // 文件树已有选中项时，右键其它文件仍应能悬停并点击菜单项。
  const fs::path ctx_root = root / "ctx-proj";
  const fs::path ctx_a = ctx_root / "ctx-a.txt";
  const fs::path ctx_b = ctx_root / "ctx-b.txt";
  write_file(ctx_a, "a\n");
  write_file(ctx_b, "b\n");
  workspace.open_folder(core::from_path(ctx_root));
  MemoryClipboard ctx_clip;
  workspace.set_clipboard(&ctx_clip);
  PositionPainter p_ctx;
  workspace.draw(p_ctx);
  for (const auto& e : p_ctx.entries) {
    if (e.text == "ctx-a.txt" && e.x < 240) {
      const double cy = e.baseline - p_ctx.ascent() + p_ctx.line_height() / 2;
      workspace.mouse_down(e.x + 2, cy, false);
      workspace.mouse_up(e.x + 2, cy);
      break;
    }
  }
  PositionPainter p_ctx2;
  workspace.draw(p_ctx2);
  bool opened_ctx = false;
  for (const auto& e : p_ctx2.entries) {
    if (e.text == "ctx-b.txt" && e.x < 240) {
      const double cy = e.baseline - p_ctx2.ascent() + p_ctx2.line_height() / 2;
      workspace.mouse_move(e.x + 2, cy);
      workspace.right_click(e.x + 2, cy);
      opened_ctx = true;
      break;
    }
  }
  PositionPainter p_menu;
  workspace.draw(p_menu);
  struct HoverCapture : public PositionPainter {
    std::vector<ui::Rect> hot_rects;
    void fill_rounded(ui::Rect r, double, ui::Color c) override {
      if (c.a > 0.1 && c.a < 0.3) hot_rects.push_back(r);
    }
  };
  bool clicked_copy = false;
  bool hovered_copy = false;
  for (const auto& e : p_menu.entries) {
    if (e.text != "复制路径") continue;
    const double cy = e.baseline - p_menu.ascent() + p_menu.line_height() / 2;
    workspace.mouse_move(e.x + 3, cy);
    HoverCapture p_menu_hover;
    workspace.draw(p_menu_hover);
    for (const auto& r : p_menu_hover.hot_rects)
      if (r.w > 100 && r.y <= cy && r.bottom() >= cy && r.x <= e.x && r.right() >= e.x)
        hovered_copy = true;
    workspace.mouse_down(e.x + 3, cy, false);
    workspace.mouse_up(e.x + 3, cy);
    clicked_copy = true;
    break;
  }
  check(opened_ctx && hovered_copy && clicked_copy &&
            ctx_clip.value == core::from_path(ctx_b) && fs::exists(ctx_a),
        "文件树已有选中项时右键其它文件的菜单可以悬停并点击");
}

void test_settings_single_click(const fs::path& root) {
  const fs::path project = root / "settings-click";
  fs::create_directories(project);
  ui::Workspace workspace(ui::Theme{});
  workspace.set_metrics(8, 16, 20, 15);
  workspace.resize(1280, 860);
  workspace.open_folder(core::from_path(project));
  ui::KeyEvent open;
  open.ctrl = true;
  open.code = ',';
  workspace.key(open);
  PositionPainter painter;
  workspace.draw(painter);
  const auto entry = std::find_if(painter.entries.begin(), painter.entries.end(), [](const auto& item) {
    return item.text == "自动保存";
  });
  check(entry != painter.entries.end(), "设置单击测试定位自动保存行");
  if (entry != painter.entries.end())
    workspace.mouse_down(entry->x + 1,
                         entry->baseline - painter.ascent() + painter.line_height() / 2, false);
  const core::Json saved =
      core::Json::parse(read_file(core::io_path(workspace.state_file_path())));
  const core::Json* automatic = saved.find("auto_save");
  check(automatic && automatic->is_bool() && automatic->boolean(),
        "设置行单击一次即可启用自动保存");

  // 验证 VS Code 风格独立设置标签页：作为普通标签出现在顶部标签栏，保留侧栏，可直接点 8 切换缩进、点标签 × 关闭。
  const fs::path code_file = project / "app.cpp";
  write_file(code_file, "int app_marker = 1;\n");
  workspace.open_path(core::from_path(code_file));
  workspace.key(open);  // 再按 Ctrl+, 回到设置标签页
  PositionPainter p2;
  workspace.draw(p2);
  bool saw_sidebar = false;
  bool saw_settings_tab = false;
  double seg8_x = 0, seg8_y = 0, close_x = 0, close_y = 0;
  double settings_tab_x = 0;
  double file_tab_x = 0, file_tab_y = 0;
  for (const auto& item : p2.entries) {
    if (item.text == "settings-click") saw_sidebar = true;
    if (item.text == "设置" && item.baseline >= 30 && item.baseline < 64) {
      saw_settings_tab = true;
      settings_tab_x = item.x;
    }
    if (item.text == "app.cpp" && item.baseline >= 30 && item.baseline < 64) {
      file_tab_x = item.x + 4;
      file_tab_y = item.baseline - p2.ascent() + p2.line_height() / 2;
    }
    if (item.text == "8") {
      seg8_x = item.x + 2;
      seg8_y = item.baseline - p2.ascent() + p2.line_height() / 2;
    }
  }
  for (const auto& item : p2.entries) {
    if (item.text == "×" && item.baseline >= 30 && item.baseline < 64 && item.x > settings_tab_x) {
      close_x = item.x + 2;
      close_y = item.baseline - p2.ascent() + p2.line_height() / 2;
      break;
    }
  }
  if (seg8_x > 0) workspace.mouse_down(seg8_x, seg8_y, false);
  const core::Json saved2 =
      core::Json::parse(read_file(core::io_path(workspace.state_file_path())));
  const core::Json* indent8 = saved2.find("indent");
  check(saw_sidebar && saw_settings_tab && indent8 && indent8->is_number() &&
            indent8->number() == 8,
        "设置作为独立标签页展示在标签栏，保留侧栏并可直接点击 8 切换缩进宽度");

  // 切到代码标签页后内容回到代码，且设置标签仍在顶部标签栏等待切回
  if (file_tab_x > 0) workspace.mouse_down(file_tab_x, file_tab_y, false);
  PositionPainter p_file;
  workspace.draw(p_file);
  const bool file_shown = std::any_of(p_file.entries.begin(), p_file.entries.end(), [](const auto& e) {
    return e.text.find("app_marker") != std::string::npos;
  });
  const bool tab_still_there =
      std::any_of(p_file.entries.begin(), p_file.entries.end(), [](const auto& e) {
        return e.text == "设置" && e.baseline >= 30 && e.baseline < 64;
      });
  check(file_shown && tab_still_there, "切回普通文件标签后显示文件正文且设置标签保留在标签栏");

  workspace.key(open);  // 聚焦回设置标签
  if (close_x > 0) workspace.mouse_down(close_x, close_y, false);
  PositionPainter p3;
  workspace.draw(p3);
  const bool still_open = std::any_of(p3.entries.begin(), p3.entries.end(), [](const auto& item) {
    return item.text == "工作区配置 · 本地用户目录自动保存" ||
           (item.text == "设置" && item.baseline >= 30 && item.baseline < 64);
  });
  check(!still_open, "点击设置标签页 × 按钮可关闭设置页");
}

void test_settings_apply_and_persist(const fs::path& root) {
  const fs::path project = root / "settings-persist";
  const fs::path source = project / "main.cpp";
  write_file(source, "int main() {}\n");
  ui::Workspace workspace(ui::Theme{});
  workspace.open_folder(core::from_path(project));
  workspace.open_path(source.string());
  ui::KeyEvent open;
  open.ctrl = true;
  open.code = ',';
  workspace.key(open);
  ui::KeyEvent right;
  right.key = ui::Key::Right;
  ui::KeyEvent down;
  down.key = ui::Key::Down;
  workspace.key(right);
  workspace.key(down);
  workspace.key(right);
  workspace.key(down);
  workspace.key(right);
  workspace.key(down);
  workspace.key(right);
  workspace.key(down);
  workspace.key(right);
  workspace.key(down);
  workspace.key(right);
  workspace.key(down);
  workspace.key(right);  // 使用 Tab 缩进
  ui::KeyEvent escape;
  escape.key = ui::Key::Escape;
  workspace.key(escape);
  const std::string saved = read_file(core::io_path(workspace.state_file_path()));
  core::Json settings = core::Json::parse(saved);
  const core::Json* indent = settings.find("indent");
  const core::Json* font = settings.find("font_size");
  const core::Json* wrap = settings.find("word_wrap");
  const core::Json* automatic = settings.find("auto_save");
  const core::Json* tabs = settings.find("use_tabs");
  check(indent && indent->is_number() && indent->number() == 8 && font && font->is_number() &&
            font->number() == 16 && wrap && wrap->is_bool() && wrap->boolean() && automatic &&
            automatic->is_bool() && automatic->boolean() && tabs && tabs->is_bool() &&
            tabs->boolean(),
        "设置页修改立即写入项目配置，包括使用 Tab 缩进");
  {
    ui::Workspace restored(ui::Theme{});
    restored.open_folder(core::from_path(project));
    restored.open_path(source.string());
    check(restored.font_px() == 16, "新实例恢复设置页字号");
    restored.text("// autosave\n");
    std::this_thread::sleep_for(std::chrono::milliseconds(900));
    restored.lsp_tick();
    check(read_file(source).find("// autosave\n") != std::string::npos,
          "设置页自动保存在编辑停手后实际落盘");
    ui::KeyEvent tab;
    tab.key = ui::Key::Tab;
    restored.key(tab);
    std::this_thread::sleep_for(std::chrono::milliseconds(900));
    restored.lsp_tick();
    check(read_file(source).find('\t') != std::string::npos,
          "新实例恢复使用 Tab 缩进并应用到实际编辑");
  }
}

void test_tab_button_clicks(const fs::path& root) {
  const fs::path first = root / "tab-first.cpp";
  const fs::path second = root / "tab-second.cpp";
  const std::string original = "int main() {}\n";
  write_file(first, original);
  write_file(second, "int second;\n");
  ui::Workspace workspace(ui::Theme{});
  workspace.set_metrics(8, 16, 20, 15);
  workspace.resize(1280, 860);
  workspace.open_path(first.string());
  workspace.open_path(second.string());
  const auto click = [&](const std::string& label, bool tab_only = false, bool last = false) {
    PositionPainter painter;
    workspace.draw(painter);
    for (size_t i = 0; i < painter.entries.size(); ++i) {
      const auto& entry = painter.entries[last ? painter.entries.size() - 1 - i : i];
      if (entry.text != label || (tab_only && (entry.baseline < 30 || entry.baseline >= 64)))
        continue;
      workspace.mouse_down(entry.x + 1,
                           entry.baseline - painter.ascent() + painter.line_height() / 2, false);
      return true;
    }
    return false;
  };
  const auto right_tab = [&](const std::string& label) {
    PositionPainter painter;
    workspace.draw(painter);
    for (const auto& entry : painter.entries) {
      if (entry.text != label || entry.baseline < 30 || entry.baseline >= 64) continue;
      workspace.right_click(entry.x + 1,
                            entry.baseline - painter.ascent() + painter.line_height() / 2);
      return true;
    }
    return false;
  };
  const auto middle_tab = [&](const std::string& label) {
    PositionPainter painter;
    workspace.draw(painter);
    for (const auto& entry : painter.entries) {
      if (entry.text != label || entry.baseline < 30 || entry.baseline >= 64) continue;
      workspace.middle_click(entry.x + 1,
                             entry.baseline - painter.ascent() + painter.line_height() / 2);
      return true;
    }
    return false;
  };
  check(click("tab-first.cpp", true) && workspace.title().find("tab-first.cpp") != std::string::npos,
        "点击标签文本切换到对应文件");
  check(middle_tab("tab-second.cpp") && workspace.title().find("tab-first.cpp") != std::string::npos,
        "中键只关闭目标标签且保留当前文件");
  check(click("+", true) && workspace.title().find("未命名") != std::string::npos,
        "标签栏加号新建未命名文件");
  check(click("×", true, true) && workspace.title().find("tab-first.cpp") != std::string::npos,
        "标签关闭按钮关闭未命名文件");
  check(right_tab("tab-first.cpp") && click("固定标签") && middle_tab("tab-first.cpp") &&
            workspace.title().find("tab-first.cpp") != std::string::npos,
        "固定标签不会被中键误关");
  check(click("×", true) && workspace.title().find("tab-first.cpp") != std::string::npos,
        "固定标签不会被关闭按钮误关");
  check(right_tab("tab-first.cpp") && click("取消固定"), "标签菜单可取消固定");
  workspace.text("// unsaved\n");
  {
    PositionPainter dirty_tab;
    workspace.draw(dirty_tab);
    const auto dot = std::find_if(dirty_tab.entries.begin(), dirty_tab.entries.end(),
                                  [](const auto& entry) {
                                    return entry.text == "●" && entry.baseline >= 30 &&
                                           entry.baseline < 64;
                                  });
    const auto tab_x = std::find_if(dirty_tab.entries.begin(), dirty_tab.entries.end(),
                                    [](const auto& entry) {
                                      return entry.text == "×" && entry.baseline >= 30 &&
                                             entry.baseline < 64;
                                    });
    check(dot != dirty_tab.entries.end() && tab_x == dirty_tab.entries.end(),
          "未保存标签未悬停时只显示圆点不与关闭叉重叠");
    if (dot != dirty_tab.entries.end()) {
      workspace.mouse_move(dot->x + 6,
                           dot->baseline - dirty_tab.ascent() + dirty_tab.line_height() / 2);
      check(workspace.take_move_redraw(), "悬停标签圆点触发重绘以切换关闭叉");
    }
  }
  check(click("×", true), "未保存标签悬停后显示关闭叉并可点击打开确认菜单");
  ui::KeyEvent escape;
  escape.key = ui::Key::Escape;
  workspace.key(escape);
  workspace.mouse_up(600, 300);
  workspace.mouse_move(600, 300);
  (void)workspace.take_move_redraw();
  workspace.mouse_move(605, 305);
  check(!workspace.take_move_redraw(), "纯编辑区内部移动鼠标不触发全窗重绘");
  PositionPainter painter;
  workspace.draw(painter);
  check(workspace.title().find("tab-first.cpp") != std::string::npos &&
            read_file(first) == original &&
            std::any_of(painter.entries.begin(), painter.entries.end(), [](const auto& entry) {
              return entry.text == "●";
            }),
        "取消关闭后保留未保存修改且不写磁盘");
}

void test_tab_drag_and_overflow(const fs::path& root) {
  ui::Workspace reordered(ui::Theme{});
  reordered.set_metrics(8, 16, 20, 15);
  reordered.resize(1280, 860);
  write_file(root / "drag-first.cpp", "int first;\n");
  write_file(root / "drag-second.cpp", "int second;\n");
  reordered.open_path((root / "drag-first.cpp").string());
  reordered.open_path((root / "drag-second.cpp").string());
  PositionPainter before;
  reordered.draw(before);
  const auto first = std::find_if(before.entries.begin(), before.entries.end(), [](const auto& entry) {
    return entry.text == "drag-first.cpp";
  });
  const auto second = std::find_if(before.entries.begin(), before.entries.end(), [](const auto& entry) {
    return entry.text == "drag-second.cpp";
  });
  check(first != before.entries.end() && second != before.entries.end(), "拖拽测试找到两个标签");
  if (first != before.entries.end() && second != before.entries.end()) {
    const double y = first->baseline - before.ascent() + before.line_height() / 2;
    reordered.mouse_down(first->x + 1, y, false);
    reordered.mouse_move(second->x + 1, y);
    reordered.mouse_up(second->x + 1, y);
  }
  PositionPainter after;
  reordered.draw(after);
  const auto moved_first = std::find_if(after.entries.begin(), after.entries.end(), [](const auto& entry) {
    return entry.text == "drag-first.cpp";
  });
  const auto moved_second = std::find_if(after.entries.begin(), after.entries.end(), [](const auto& entry) {
    return entry.text == "drag-second.cpp";
  });
  check(moved_first != after.entries.end() && moved_second != after.entries.end() &&
            moved_second->x < moved_first->x && reordered.title().find("drag-first.cpp") != std::string::npos,
        "拖动标签可重排且保持被拖文件处于活动状态");

  ui::Workspace workspace(ui::Theme{});
  workspace.set_metrics(8, 16, 20, 15);
  workspace.resize(640, 860);
  for (int i = 0; i < 16; ++i) {
    const fs::path file = root / ("overflow-" + std::to_string(i) + ".cpp");
    write_file(file, "int value;\n");
    workspace.open_path(file.string());
  }
  PositionPainter crowded;
  workspace.draw(crowded);
  const auto plus = std::find_if(crowded.entries.begin(), crowded.entries.end(), [](const auto& entry) {
    return entry.text == "+" && entry.baseline >= 30 && entry.baseline < 64;
  });
  check(plus != crowded.entries.end() && plus->x + crowded.text_width("+") <= 608,
        "窄窗口大量标签不会把新建按钮挤到拆分按钮上");
  const auto initial_first = std::find_if(crowded.entries.begin(), crowded.entries.end(), [](const auto& entry) {
    return entry.text == "overflow-0.cpp";
  });
  const std::string active_title = workspace.title();
  if (plus != crowded.entries.end()) workspace.scroll_at(plus->x - 20, 47, -50);
  PositionPainter scrolled;
  workspace.draw(scrolled);
  const auto scrolled_first = std::find_if(scrolled.entries.begin(), scrolled.entries.end(), [](const auto& entry) {
    return entry.text == "overflow-0.cpp";
  });
  check(scrolled_first != scrolled.entries.end() &&
            (initial_first == crowded.entries.end() || initial_first->x < 288) &&
            scrolled_first->x >= 288 && workspace.title() == active_title,
        "标签栏滚轮浏览早期标签且不切换文件");
  ui::KeyEvent previous;
  previous.ctrl = true;
  previous.key = ui::Key::PageUp;
  for (int i = 0; i < 15; ++i) workspace.key(previous);
  PositionPainter keyboard_first;
  workspace.draw(keyboard_first);
  check(workspace.title().find("overflow-0.cpp") != std::string::npos &&
            std::any_of(keyboard_first.entries.begin(), keyboard_first.entries.end(), [](const auto& entry) {
              return entry.text == "overflow-0.cpp" && entry.x >= 288 && entry.x < 564;
            }),
        "Ctrl+PageUp 切换到首个标签并自动滚动到可视区");
  workspace.key(previous);
  PositionPainter keyboard_last;
  workspace.draw(keyboard_last);
  check(workspace.title().find("overflow-15.cpp") != std::string::npos &&
            std::any_of(keyboard_last.entries.begin(), keyboard_last.entries.end(), [](const auto& entry) {
              return entry.text == "overflow-15.cpp" && entry.x >= 288 && entry.x < 564;
            }),
        "Ctrl+PageUp 循环到末尾标签并自动向右滚动");
}

void test_custom_keymap() {
  const fs::path file = core::to_path(ui::keybindings_path());
  write_file(file, R"({"bindings":{"file.new":"ctrl+alt+b","file.close":"ctrl+k n"}})");
  {
    ui::Workspace workspace(ui::Theme{});
    ui::KeyEvent single;
    single.ctrl = true;
    single.alt = true;
    single.code = 'b';
    workspace.key(single);
    check(workspace.title().find("未命名") != std::string::npos,
          "单键自定义快捷键执行新建命令");
    ui::KeyEvent chord;
    chord.ctrl = true;
    chord.code = 'k';
    workspace.key(chord);
    check(workspace.title().find("未命名") != std::string::npos,
          "自定义组合键只按前缀不会执行命令");
    ui::KeyEvent second;
    second.code = 'n';
    workspace.key(second);
    check(workspace.title().find("未命名") == std::string::npos,
          "自定义 Ctrl+K N 组合键执行关闭命令");
  }
  std::error_code ec;
  fs::remove(file, ec);
}

void test_command_arguments(const fs::path& root) {
  const fs::path first = root / "argument-first";
  const fs::path second = root / "argument-second";
  const fs::path file = first / "opened.cpp";
  write_file(file, "int main() {}\n");
  write_file(second / "other.cpp", "int other;\n");
  ui::Workspace workspace(ui::Theme{});
  workspace.open_arguments({core::from_path(first), core::from_path(second), core::from_path(file)});
  std::error_code ec;
  check(fs::equivalent(core::to_path(workspace.last_workspace()), first, ec) && !ec,
        "命令行首目录成为主工作区且后续目录保留");
  check(workspace.title().find("opened.cpp") != std::string::npos &&
            read_file(core::io_path(workspace.state_file_path())).find("argument-second") !=
                std::string::npos,
        "目录与文件混合参数不会丢掉文件或新增根");

  // 回归：单文件打开推断出的父目录不得覆盖 last_workspace_，close_folder() 会清掉自动重开目录。
  const fs::path stray_dir = root / "stray-dir";
  const fs::path stray_file = stray_dir / "solo.cpp";
  write_file(stray_file, "int x = 1;\n");
  {
    ui::Workspace ws_solo(ui::Theme{});
    ws_solo.resize(1280, 860);
    ws_solo.open_path(stray_file.string());
    check(ws_solo.last_workspace().find("stray-dir") == std::string::npos,
          "单文件打开时不会污染 last_workspace 导致下次强行打开该子目录");
    ws_solo.open_folder(first.string());
    check(fs::equivalent(core::to_path(ws_solo.last_workspace()), first, ec) && !ec,
          "显式 open_folder 会记录 last_workspace");
    ws_solo.close_folder();
    check(ws_solo.last_workspace().empty() && ws_solo.root_dir().empty() &&
              ws_solo.tab_count() == 0,
          "close_folder() 清空 last_workspace 与工作区状态并回到欢迎屏");

    // 回归：空工作区停在欢迎屏时绝不扫描 "." 或 "/" 触发 macOS 文稿/下载 TCC 权限提示。
    ws_solo.resize(1280, 860);
    PositionPainter pp_empty;
    ws_solo.draw(pp_empty);
    const bool scanned_downloads_or_cmake = std::any_of(
        pp_empty.entries.begin(), pp_empty.entries.end(), [](const auto& e) {
          return e.text.rfind("CMake:", 0) == 0;
        });
    const bool has_ssh_welcome = std::any_of(
        pp_empty.entries.begin(), pp_empty.entries.end(), [](const auto& e) {
          return e.text.find("连接远端 SSH") != std::string::npos;
        });
    check(!scanned_downloads_or_cmake && has_ssh_welcome,
          "空欢迎屏绝不回退扫描当前工作目录/根目录触发 CMake 状态栏与系统目录权限弹窗");

    // 回归：Retina 2x 下 ImageTabContent 按 2x 物理像素分辨率重采样，避免先降到 1x 逻辑像素再被拉伸模糊。
    cairo_surface_t* s_ret = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, 1000, 800);
    cairo_surface_set_device_scale(s_ret, 2.0, 2.0);
    cairo_t* cr_ret = cairo_create(s_ret);
    ui::CairoPainter cp_ret(cr_ret, 500, 400, 15.0);
    check(std::abs(cp_ret.pixel_scale() - 2.0) < 1e-3,
          "CairoPainter::pixel_scale 正确读出 Retina 2x 设备缩放比");
    core::Document img_doc = core::Document::blank();
    std::vector<unsigned char> rgba(800u * 800u * 4u, 0u);
    for (int y = 0; y < 800; ++y) {
      for (int x = 0; x < 800; ++x) {
        const unsigned char v = (y % 2 == 0) ? 240u : 20u;
        const size_t off = (static_cast<size_t>(y) * 800u + x) * 4u;
        rgba[off + 0] = v;
        rgba[off + 1] = v;
        rgba[off + 2] = v;
        rgba[off + 3] = 255u;
      }
    }
    ui::ImageTabContent img(img_doc, std::move(rgba), 800, 800);
    img.draw(cp_ret, ui::resolve_theme("Quanta Light"), {0, 0, 400, 400}, false);
    cairo_surface_flush(s_ret);
    const unsigned char* px = cairo_image_surface_get_data(s_ret);
    const int st = cairo_image_surface_get_stride(s_ret);
    int distinct = 0;
    unsigned char prev_b = px[100 * st + 400];
    for (int py = 100; py < 120; ++py) {
      const unsigned char b = px[py * st + 400];
      if (std::abs(static_cast<int>(b) - static_cast<int>(prev_b)) > 20) ++distinct;
      prev_b = b;
    }
    check(distinct >= 4, "Retina 2x 下图片预览保留高分物理像素细节不被 1x 中间缓存糊掉");
    cairo_destroy(cr_ret);
    cairo_surface_destroy(s_ret);
  }
}

void test_similar_workspace_roots(const fs::path& root) {
  const fs::path app = root / "app";
  const fs::path other = root / "app-other";
  write_file(app / "main.cpp", "int main() {}\n");
  write_file(other / "other.cpp", "int other;\n");
  ui::Workspace workspace(ui::Theme{});
  workspace.set_metrics(8, 16, 20, 15);
  workspace.resize(1280, 860);
  workspace.open_folder(app.string());
  workspace.add_workspace_folder(other.string());
  ui::KeyEvent quick;
  quick.ctrl = true;
  quick.code = 'p';
  workspace.key(quick);
  PositionPainter painter;
  workspace.draw(painter);
  const bool wrong_relative = std::any_of(
      painter.entries.begin(), painter.entries.end(), [](const auto& entry) {
        return entry.text.find("../app-other") != std::string::npos ||
               entry.text.find("..\\app-other") != std::string::npos;
      });
  check(!wrong_relative, "相似前缀的相邻工作区不会显示错误的 ../ 相对路径");
}

void test_reopen_same_file(const fs::path& root) {
#ifndef _WIN32
  // 只有 Windows 的文件系统不区分大小写，"大小写变体归一"在 POSIX 上是两个独立文件。
  (void)root;
  std::printf("SKIP 大小写变体重开（大小写敏感平台不适用）\n");
#else
  const fs::path source = root / "case-open.txt";
  write_file(source, "original\n");
  ui::Workspace workspace(ui::Theme{});
  workspace.set_metrics(8, 16, 20, 15);
  workspace.resize(1280, 860);
  workspace.open_path(source.string());
  workspace.text("unsaved\n");
  workspace.open_path(source.string());
  const fs::path upper = root / "CASE-OPEN.TXT";
  workspace.open_path(upper.string());
  ui::KeyEvent save;
  save.ctrl = true;
  save.code = 's';
  workspace.key(save);
  PositionPainter painter;
  workspace.draw(painter);
  int names = 0;
  for (const auto& entry : painter.entries)
    if (entry.text == "case-open.txt" && entry.baseline >= 30 && entry.baseline < 64) ++names;
  check(names == 1 && read_file(source).find("unsaved") != std::string::npos,
        "重复打开及 Windows 大小写路径只聚焦原标签并保留未保存内容");
  {
    ui::Workspace reopened(ui::Theme{});
    reopened.open_path(source.string());
    ui::KeyEvent close;
    close.ctrl = true;
    close.code = 'w';
    reopened.key(close);
    reopened.open_path(upper.string());
    const std::string saved = read_file(core::io_path(reopened.state_file_path()));
    check(saved.find("case-open.txt") == std::string::npos &&
              saved.find("CASE-OPEN.TXT") != std::string::npos,
          "大小写变体重开后最近记录不保留重复旧路径");
  }
#endif
}

void test_native_path_pickers(const fs::path& root) {
  const fs::path file = root / "native-open.txt";
  const fs::path added = root / "added";
  write_file(file, "native open\n");
  fs::create_directories(added);
  ui::Workspace workspace(ui::Theme{});
  bool open_called = false;
  bool folder_called = false;
  std::string open_start;
  workspace.pick_file = [&](const std::string& start) {
    open_called = true;
    open_start = start;
    return file.string();
  };
  workspace.pick_folder = [&](const std::string&) {
    folder_called = true;
    return added.string();
  };
  workspace.open_folder(root.string());
  ui::KeyEvent open;
  open.ctrl = true;
  open.code = 'o';
  workspace.key(open);
  check(open_called, "打开文件调用原生路径选择器");
  check(core::to_path(open_start).lexically_normal() == root.lexically_normal(),
        "原生打开文件以当前工作区根目录为起点");

  ui::KeyEvent commands;
  commands.ctrl = true;
  commands.shift = true;
  commands.code = 'p';
  workspace.key(commands);
  workspace.text("添加文件夹到工作区");
  ui::KeyEvent enter;
  enter.key = ui::Key::Enter;
  workspace.key(enter);
  workspace.save_settings();
  check(folder_called, "添加文件夹到工作区调用原生路径选择器");
  check(read_file(core::io_path(workspace.state_file_path())).find("added") != std::string::npos,
        "原生选择的工作区路径已加入并保存");

  const std::string before_cancel = workspace.title();
  std::string cancel_start;
  workspace.pick_file = [&](const std::string& start) {
    cancel_start = start;
    return std::string();
  };
  workspace.key(open);
  check(workspace.title() == before_cancel, "取消原生打开文件不改变当前标签");
  check(core::to_path(cancel_start).lexically_normal() == file.lexically_normal(),
        "原生打开文件再次打开时以活动文件为起点");
  folder_called = false;
  workspace.pick_folder = [&](const std::string&) {
    folder_called = true;
    return std::string();
  };
  workspace.key(commands);
  workspace.text("打开文件夹");
  workspace.key(enter);
  check(folder_called && workspace.title() == before_cancel,
        "打开文件夹调用原生选择器且取消不改变工作区");

  std::string save_suggested;
  workspace.pick_save_file = [&](const std::string& suggested) {
    save_suggested = suggested;
    return std::string();
  };
  ui::KeyEvent save_as;
  save_as.ctrl = true;
  save_as.shift = true;
  save_as.code = 's';
  workspace.key(save_as);
  check(core::to_path(save_suggested).lexically_normal() == file.lexically_normal(),
        "已有文件另存为向原生选择器传递父目录和文件名");
}

void test_control_rendering(const fs::path& root) {
  const auto render = [&root](const fs::path& output, const ui::KeyEvent& event) {
    cairo_surface_t* surface = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, 1280, 860);
    cairo_t* cr = cairo_create(surface);
    bool ok = true;
    {
      ui::CairoPainter painter(cr, 1280, 860, 15);
      ui::Workspace workspace(ui::resolve_theme("Quanta Light"));
      workspace.set_metrics(painter.advance(), painter.advance_wide(), painter.line_height(),
                            painter.ascent());
      workspace.resize(1280, 860);
      workspace.open_folder(root.string());
      workspace.key(event);
      workspace.draw(painter);
    }
    ok = cairo_surface_write_to_png(surface, output.string().c_str()) == CAIRO_STATUS_SUCCESS;
    cairo_destroy(cr);
    cairo_surface_destroy(surface);
    return ok && fs::file_size(output) > 1000;
  };
  ui::KeyEvent problems;
  problems.ctrl = true;
  problems.shift = true;
  problems.code = 'm';
  check(render("build/agent/control-problems.png", problems), "问题面板真实 Cairo 渲染");
  ui::KeyEvent open;
  open.ctrl = true;
  open.code = 'o';
  check(render("build/agent/control-dialog.png", open), "文件对话框真实 Cairo 渲染");
  ui::KeyEvent terminal;
  terminal.ctrl = true;
  terminal.code = '`';
  check(render("build/agent/control-terminal.png", terminal), "终端真实 Cairo 渲染");
  ui::KeyEvent settings;
  settings.ctrl = true;
  settings.code = ',';
  check(render("build/agent/control-settings.png", settings), "设置页真实 Cairo 渲染");

  for (const auto& [theme_name, out_png] : {
           std::pair{"Quanta Light", "build/agent/control-remote-auth.png"},
           std::pair{"Quanta Dark", "build/agent/control-remote-auth-dark.png"},
       }) {
    cairo_surface_t* surface = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, 1280, 860);
    cairo_t* cr = cairo_create(surface);
    {
      ui::CairoPainter painter(cr, 1280, 860, 15);
      ui::Workspace workspace(ui::resolve_theme(theme_name));
      workspace.set_metrics(painter.advance(), painter.advance_wide(), painter.line_height(),
                            painter.ascent());
      workspace.resize(1280, 860);
      workspace.open_folder(root.string());
      workspace.set_theme(ui::resolve_theme(theme_name));
      workspace.remote_panel().set_hosts({
          {"LGA4189", "wtz@100.124.152.6", {"/home/wtz/quant"}, true},
          {"R730XD_ALY", "wtz@127.0.0.1:22222", {}, false},
      });
      workspace.draw(painter);
      // 点击活动栏第 6 个远程开发图标展开侧边栏并弹出 SSH 认证输入框
      workspace.mouse_down(24, 30 + 8 + 5 * 46 + 20, false);
      workspace.open_auth_prompt("Enter passphrase for key '/Users/wtz/.ssh/r730xd_mldsa':",
                                 true, [](const std::string&) {}, []() {});
      workspace.text("my-passphrase");
      workspace.draw(painter);
    }
    const bool ok = cairo_surface_write_to_png(surface, out_png) == CAIRO_STATUS_SUCCESS;
    cairo_destroy(cr);
    cairo_surface_destroy(surface);
    check(ok && fs::file_size(out_png) > 1000,
          (std::string("远程图标与认证框渲染: ") + theme_name).c_str());
  }
}

void test_timeline_commit_diff_click(const fs::path& root) {
  const fs::path dir = root / "timeline-diff";
  const fs::path file = dir / "sub" / "demo.cpp";
  write_file(file, "int v = 2;\n");

  ui::Workspace workspace(ui::Theme{});
  workspace.set_metrics(8, 16, 20, 15);
  workspace.resize(1280, 860);
  std::vector<std::string> git_cmds;
  workspace.set_git_runner([&](const std::string& cmd) -> std::string {
    git_cmds.push_back(cmd);
    if (cmd.find(" log ") != std::string::npos) {
      return "abc1234\t2026-12-08\tsecond\ndef5678\t2026-12-07\tfirst\n";
    }
    // shell_quote 在 Windows 用双引号、POSIX 用单引号，断言不能依赖引号字符。
    if (cmd.find("abc1234^:./sub/demo.cpp") != std::string::npos) return "int old_line = 1;\n";
    if (cmd.find("abc1234:./sub/demo.cpp") != std::string::npos) return "int new_line = 2;\n";
    if (cmd.find("def5678^:./sub/demo.cpp") != std::string::npos) return "";
    if (cmd.find("def5678:./sub/demo.cpp") != std::string::npos) return "int init_line = 0;\n";
    return {};
  });
  workspace.open_folder(dir.string());
  workspace.open_path(file.string());

  const auto click_entry = [&](const std::string& label) {
    PositionPainter painter;
    workspace.draw(painter);
    for (const auto& entry : painter.entries) {
      if (entry.text != label) continue;
      workspace.mouse_down(entry.x + 1,
                           entry.baseline - painter.ascent() + painter.line_height() / 2, false);
      return true;
    }
    return false;
  };
  const auto shown = [&](const std::string& needle) {
    PositionPainter painter;
    workspace.draw(painter);
    for (const auto& entry : painter.entries)
      if (entry.text.find(needle) != std::string::npos) return true;
    return false;
  };

  check(click_entry("abc1234  2026-12-08") && shown("abc1234  demo.cpp") && shown("old_line") &&
            shown("new_line") && !shown("Word Wrap"),
        "打开文件夹后点击时间线 git 提交会弹出前后版本 DiffView 且不展示独立 Word Wrap 按钮");
  ui::KeyEvent alt_z;
  alt_z.alt = true;
  alt_z.code = 'z';
  workspace.key(alt_z);
  const std::string saved_cfg = read_file(core::io_path(workspace.state_file_path()));
  const core::Json parsed_cfg = core::Json::parse(saved_cfg);
  const core::Json* wrap_cfg = parsed_cfg.find("word_wrap");
  check(wrap_cfg && wrap_cfg->is_bool() && wrap_cfg->boolean(),
        "在 DiffView 中按 Alt+Z 统一切换全局 Word Wrap 设置");
  workspace.key(alt_z);
  check(click_entry("def5678  2026-12-07") && shown("def5678  demo.cpp") && shown("init_line") &&
            !shown("old_line"),
        "打开 DiffView 时点击时间线另一条提交会切换到对应 diff");
  // 验证水平滚动与标题栏关闭按钮：向右滚后代码横坐标左移，点 × 关闭 DiffView。
  const auto find_x = [&](const std::string& needle) -> double {
    PositionPainter painter;
    workspace.draw(painter);
    for (const auto& entry : painter.entries)
      if (entry.text.find(needle) != std::string::npos) return entry.x;
    return -1;
  };
  const double before_x = find_x("init_line");
  ui::KeyEvent right;
  right.key = ui::Key::Right;
  workspace.key(right);
  // 一行很短时 max_scroll_x 为 0；这里通过点击 × 直接验证关闭。
  const auto click_diff_close = [&] {
    PositionPainter painter;
    workspace.draw(painter);
    for (const auto& entry : painter.entries) {
      if (entry.text == "×" && entry.baseline >= 86) {
        workspace.mouse_down(entry.x + 1,
                             entry.baseline - painter.ascent() + painter.line_height() / 2, false);
        return true;
      }
    }
    return false;
  };
  check(before_x > 0 && click_diff_close() && shown("def5678  demo.cpp"),
        "点击 DiffView 标题栏关闭按钮先弹确认而不直接关闭");
  ui::KeyEvent confirm_close;
  confirm_close.key = ui::Key::Enter;
  workspace.key(confirm_close);
  check(!shown("def5678  demo.cpp"), "确认关闭后点击标题栏关闭按钮才退出差异视图");
}

void test_diff_tab_split_scroll_and_lifecycle(const fs::path& root) {
  const fs::path dir = root / "diff-tab";
  const fs::path left = dir / "left.cpp";
  const fs::path right = dir / "right.cpp";
  std::string body_a;
  std::string body_b;
  for (int i = 0; i < 80; ++i) {
    body_a += "int a_line_" + std::to_string(i) + " = " + std::to_string(i) + ";\n";
    body_b += "int b_line_" + std::to_string(i) + " = " + std::to_string(i + 1) + ";\n";
  }
  write_file(left, body_a);
  write_file(right, body_b);

  ui::Workspace workspace(ui::Theme{});
  workspace.set_metrics(8, 16, 20, 15);
  workspace.resize(1280, 860);
  workspace.open_folder(dir.string());
  workspace.open_path(left.string());
  workspace.compare_files(left.string(), right.string());
  check(workspace.tab_count() == 2 && workspace.active_tab_index() == 1 && !workspace.dirty(),
        "对比差异以独立标签页打开且不产生脏标记");
  MemoryClipboard diff_clip;
  workspace.set_clipboard(&diff_clip);
  PositionPainter p_sel;
  workspace.draw(p_sel);
  double sel_x = -1;
  double sel_y = -1;
  std::string sel_text;
  for (const auto& e : p_sel.entries) {
    if (e.text.find("b_line_0") != std::string::npos) {
      sel_x = e.x;
      sel_y = e.baseline;
      sel_text = e.text;
      break;
    }
  }
  if (sel_x >= 0) {
    workspace.mouse_down(sel_x + 0.5, sel_y - 7, false);
    workspace.mouse_move(sel_x + static_cast<double>(sel_text.size()) * 8.0 + 0.5, sel_y - 7);
    workspace.mouse_up(sel_x + static_cast<double>(sel_text.size()) * 8.0 + 0.5, sel_y - 7);
    ui::KeyEvent copy_ev;
    copy_ev.ctrl = true;
    copy_ev.code = 'c';
    workspace.key(copy_ev);
  }
  check(sel_x >= 0 && diff_clip.value == sel_text && diff_clip.value.find("b_line_0") != std::string::npos,
        "DiffView 拖选文本后按 Ctrl+C 可复制选区内容");

  bool save_dialog_called = false;
  workspace.pick_save_file = [&](const std::string&) {
    save_dialog_called = true;
    return std::string();
  };
  ui::KeyEvent save_ev;
  save_ev.ctrl = true;
  save_ev.code = 's';
  workspace.key(save_ev);
  check(!save_dialog_called, "在 Diff 虚拟标签页按 Ctrl+S 不会误触发另存为对话框");

  // 分屏后左侧保留 left.cpp，右侧或当前显示 Diff 标签页，鼠标悬停哪一侧就独立亚行滚动哪一侧。
  ui::KeyEvent split;
  split.ctrl = true;
  split.code = '\\';
  workspace.key(split);
  PositionPainter p0;
  workspace.draw(p0);
  double diff_x0 = -1;
  double diff_y0 = -1;
  for (const auto& e : p0.entries) {
    if (e.text.find("b_line_0") != std::string::npos) {
      diff_x0 = e.x;
      diff_y0 = e.baseline;
      break;
    }
  }
  workspace.scroll_at(diff_x0 + 10, 300, 0.25, false);
  PositionPainter p1;
  workspace.draw(p1);
  double diff_y1 = -1;
  for (const auto& e : p1.entries) {
    if (e.text.find("b_line_0") != std::string::npos) {
      diff_y1 = e.baseline;
      break;
    }
  }
  check(diff_y0 > 0 && std::abs((diff_y0 - diff_y1) - 5.0) < 1e-6,
        "分屏模式下鼠标悬停 Diff 标签页区支持 0.25 行亚行连续滚动");

  int last_cursor = -1;
  workspace.on_cursor = [&](int c) { last_cursor = c; };
  // Esc 或 Ctrl+W 均可关闭 Diff 标签页并回到普通文件标签，同时指针立即切回编辑区 I 形光标。
  ui::KeyEvent esc;
  esc.key = ui::Key::Escape;
  workspace.key(esc);
  check(workspace.tab_count() == 2, "按 Esc 关闭 Diff 标签页前先弹确认");
  ui::KeyEvent confirm_esc;
  confirm_esc.key = ui::Key::Enter;
  workspace.key(confirm_esc);
  check(workspace.tab_count() == 1 && workspace.active_tab_index() == 0,
        "确认按 Esc 关闭后可切回代码标签");
  workspace.mouse_move(48 + 240 + 120, 200);
  check(last_cursor == 3, "编辑器正文区域显示 I 形文本光标");
  workspace.mouse_move(48 + 240 + 20, 200);
  check(last_cursor == 0, "编辑器行号与折叠栏区域恢复普通指针光标");
}

void test_header_source_switch(const fs::path& root) {
  const fs::path project = root / "header-nav";
  const fs::path source = project / "demo.cpp";
  write_file(source, "int demo() { return 1; }\n");
  write_file(project / "demo.h", "int demo();\n");
  ui::Workspace workspace(ui::Theme{});
  workspace.set_metrics(8, 16, 20, 15);
  workspace.resize(1280, 860);
  workspace.open_folder(project.string());
  workspace.open_path(source.string());
  ui::KeyEvent alt_o;
  alt_o.alt = true;
  alt_o.code = 'o';
  workspace.key(alt_o);
  check(workspace.title().find("demo.h") != std::string::npos,
        "Alt+O 从源文件切到同名头文件");
  workspace.key(alt_o);
  check(workspace.title().find("demo.cpp") != std::string::npos,
        "Alt+O 再切回同名源文件");
}

void test_quit_discard_clears_recovery(const fs::path& root) {
  const fs::path project = root / "quit-recovery";
  const fs::path file = project / "a.txt";
  write_file(file, "one\n");
  ui::Workspace workspace(ui::Theme{});
  workspace.set_metrics(8, 16, 20, 15);
  workspace.resize(1280, 860);
  workspace.open_folder(project.string());
  workspace.open_path(file.string());
  workspace.text("X");
  workspace.lsp_tick();  // 记录新版本、安排 1 秒后落盘
  std::this_thread::sleep_for(std::chrono::milliseconds(1100));
  workspace.lsp_tick();  // 真正写 settings.json 的热退出快照
  const fs::path settings = core::io_path(workspace.state_file_path());
  const auto recovery_count = [&settings] {
    std::ifstream in(settings);
    if (!in) return static_cast<size_t>(999);
    const std::string text((std::istreambuf_iterator<char>(in)),
                           std::istreambuf_iterator<char>());
    std::string err;
    const core::Json json = core::Json::parse(text, &err);
    const core::Json* recovery = json.find("recovery");
    return recovery && recovery->array_items() ? recovery->array_items()->size()
                                               : static_cast<size_t>(0);
  };
  check(recovery_count() == 1, "脏文档的热退出快照已经落盘");
  workspace.request_quit();
  ui::KeyEvent left;
  left.key = ui::Key::Left;
  workspace.key(left);
  ui::KeyEvent enter;
  enter.key = ui::Key::Enter;
  workspace.key(enter);
  check(workspace.quit(), "选择「不保存，直接退出」后程序退出");
  check(recovery_count() == 0, "不保存退出会清掉恢复快照，下次启动不会复活被丢弃的编辑");
  {
    ui::Workspace clean(ui::Theme{});
    clean.set_metrics(8, 16, 20, 15);
    clean.resize(1280, 860);
    clean.request_quit();
    check(!clean.quit(), "即使没有未保存文件，退出程序也先弹确认");
    PositionPainter dlg;
    clean.draw(dlg);
    check(painter_has_text(dlg, "确定要退出 Quanta 吗？") && painter_has_text(dlg, "取消"),
          "退出确认使用居中模态弹窗而不是右键菜单");
    ui::KeyEvent esc_exit;
    esc_exit.key = ui::Key::Escape;
    clean.key(esc_exit);
    check(!clean.quit(), "退出确认弹窗按 Esc 取消后程序保持运行");
    clean.request_quit();
    ui::KeyEvent confirm_quit;
    confirm_quit.key = ui::Key::Enter;
    clean.key(confirm_quit);
    check(clean.quit(), "退出确认菜单选择确认后才真正退出程序");
  }
}

void test_python_jedi_workspace_completion(const fs::path& root) {
  std::string interpreter;
  for (const std::string& candidate :
       {std::string("/opt/anaconda3/bin/python"), std::string(core::shell::kPython)}) {
    std::string cmd = core::shell::quote(candidate);
    std::error_code ec;
    if (!fs::exists(candidate, ec) && candidate.find('/') != std::string::npos) continue;
    if (platform::exec(cmd + " -c " + core::shell::quote("import jedi")).code == 0) {
      interpreter = candidate;
      break;
    }
  }
  if (interpreter.empty()) {
    std::printf("SKIP 未找到带 Jedi 的 Python 解释器，跳过编辑器 Jedi 补全回归\n");
    return;
  }
  const bool has_pandas =
      platform::exec(core::shell::quote(interpreter) + " -c " +
                     core::shell::quote("import pandas")).code == 0;
  const fs::path project = root / "jedi-python-project";
  write_file(project / "main.py", "value = [1, 2, 3]\nvalue.");
  {
    core::Json launch = core::Json::object();
    launch.set("version", core::Json("0.2.0"));
    launch.set("configurations", core::Json::array());
    launch.set("pythonInterpreter", core::Json(interpreter));
    write_file(project / ".quanta" / "launch.json", launch.dump());
  }
  platform::Subprocess transport;
  core::PythonCompleter completer;
  completer.attach(&transport);
  ui::Workspace ws(ui::Theme{});
  ws.set_metrics(8, 16, 20, 15);
  ws.resize(1280, 860);
  ws.set_python_completer(&completer);
  ws.open_folder(project.string());
  ws.open_path((project / "main.py").string());
  ui::KeyEvent end_key;
  end_key.key = ui::Key::End;
  end_key.ctrl = true;
  ws.key(end_key);
  ws.text("ap");
  const auto wait_label = [&](const std::string& label) {
    for (int i = 0; i < 300; ++i) {
      completer.pump();
      ws.lsp_tick();
      PositionPainter p;
      ws.draw(p);
      if (painter_has_exact(p, label)) return true;
      std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    return false;
  };
  check(wait_label("append"), "项目解释器 Jedi 补全：编辑器输入 value.ap 弹出 append");
  ui::KeyEvent tab;
  tab.key = ui::Key::Tab;
  ws.key(tab);
  check(ws.active_document_text().find("value.append") != std::string::npos,
        "项目解释器 Jedi 补全：Tab 接受后补全为 value.append");
  if (has_pandas) {
    const fs::path second = project / "pd_test.py";
    write_file(second, "import pandas as pd\npd.");
    ws.open_path(second.string());
    ws.key(end_key);
    ws.text("Da");
    check(wait_label("DataFrame"), "项目解释器 Jedi 补全：pandas 属性补全 DataFrame");
    ui::KeyEvent esc;
    esc.key = ui::Key::Escape;
    ws.key(esc);
  }
  completer.stop();
}

void test_real_pylsp_workspace_completion(const fs::path& root) {
  const std::string pylsp = "python3";
  if (platform::exec(pylsp + " -m pylsp --version").code != 0) {
    std::printf("SKIP 未安装 pylsp，跳过真实 workspace Python 补全回归\n");
    return;
  }
  const fs::path project = root / core::to_path("真实 Python 项目");
  const fs::path source = project / "main.py";
  write_file(source, "value = 1\n");
  platform::Subprocess transport;
  core::LspClient lsp;
  lsp.attach(&transport);
  ui::Workspace ws(ui::Theme{});
  ws.set_metrics(8, 16, 20, 15);
  ws.resize(1280, 860);
  ws.tool_checker = [](const std::string& cmd) {
    return cmd.find("-m pylsp") != std::string::npos || cmd == "pylsp";
  };
  ws.set_lsp_servers(nullptr, &lsp);
  ws.open_folder(project.string());
  ws.open_path(source.string());
  for (int i = 0; i < 200; ++i) {
    lsp.pump();
    ws.lsp_tick();
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
  }
  check(lsp.running(), "真实 workspace pylsp 启动");
  ui::KeyEvent end_key;
  end_key.key = ui::Key::End;
  end_key.ctrl = true;
  ws.key(end_key);
  ui::KeyEvent enter;
  enter.key = ui::Key::Enter;
  ws.key(enter);
  // 输入一次 "v"，等待 pylsp 返回补全后再用 Tab 补全成 value。
  ws.text("v");
  lsp.pump();
  ws.lsp_tick();
  bool have_popup = false;
  for (int i = 0; i < 150 && !have_popup; ++i) {
    lsp.pump();
    ws.lsp_tick();
    PositionPainter p;
    ws.draw(p);
    for (const auto& e : p.entries)
      if (e.text == "value") have_popup = true;
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
  }
  check(have_popup, "真实 pylsp：编辑器输入前缀后自动弹出补全含 value");
  ui::KeyEvent tab;
  tab.key = ui::Key::Tab;
  ws.key(tab);
  check(ws.active_document_text().find("vvalue") == std::string::npos &&
            ws.active_document_text().find("value") != std::string::npos,
        "真实 pylsp：Tab 接受补全结果写入文档");
  ws.text(".");
  bool have_attr = false;
  for (int i = 0; i < 150 && !have_attr; ++i) {
    lsp.pump();
    ws.lsp_tick();
    PositionPainter p;
    ws.draw(p);
    for (const auto& e : p.entries)
      if (e.text == "bit_length" || e.text == "real") have_attr = true;
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
  }
  check(have_attr, "真实 pylsp：点号后自动弹出属性补全");
  ui::KeyEvent esc;
  esc.key = ui::Key::Escape;
  ws.key(esc);
  lsp.stop();
}

void test_real_pylsp_symbols(const fs::path& root) {
  const char* configured = std::getenv("QUANTA_TEST_PYLSP");
  const std::string pylsp(configured && *configured ? configured : "pylsp");
  if (!tool_available(pylsp)) {
    std::printf("SKIP 未安装 pylsp，跳过真实 Python LSP 回归\n");
    return;
  }
  const fs::path project = root / "real-pylsp";
  const fs::path source = project / "main.py";
  const std::string code =
      "def add(a, b):\n"
      "    return a + b\n"
      "\n"
      "value = add(1, 2)\n"
      "print(value)\n";
  std::error_code project_ec;
  fs::create_directories(core::io_path(core::from_path(project)), project_ec);
  check(!project_ec && core::write_all(core::from_path(source), code),
        "真实 pylsp 用例源码写入");
  if (project_ec) return;
  const std::string first = code.substr(0, code.find('\n'));
  const size_t def_col = first.find("add(");
  const std::string call_text = "value = add(1, 2)";
  const size_t add_col = call_text.find("add(") + 1;

  core::LspClient client;
  client.attach(std::make_unique<platform::Subprocess>());
  bool have_definition = false;
  core::LspLocation definition;
  bool have_hover = false;
  std::string hover;
  bool have_references = false;
  std::vector<core::LspLocation> references;
  bool have_completion = false;
  std::vector<core::LspCompletion> completions;
  client.on_definition = [&](int, std::vector<core::LspLocation> locations) {
    if (!locations.empty()) definition = locations.front();
    have_definition = !locations.empty();
  };
  client.on_hover = [&](int, std::string value) {
    hover = std::move(value);
    have_hover = true;
  };
  client.on_references = [&](int, std::vector<core::LspLocation> value) {
    references = std::move(value);
    have_references = true;
  };
  client.on_completion = [&](int, std::vector<core::LspCompletion> value) {
    completions = std::move(value);
    have_completion = true;
  };
  if (!client.start(core::shell::quote(pylsp), core::from_path(project))) {
    check(false, "真实 pylsp 启动失败");
    platform::remove_tree(core::from_path(project));
    return;
  }
  client.did_open(core::from_path(source), code);
  // pylsp 初始化比较慢：先空转一会儿，让 initialize/initialized/didOpen 走完。
  for (int i = 0; i < 150; ++i) {
    client.pump();
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
  }
  const int call_line = 3;
  const int value_line = 4;
  client.definition(core::from_path(source),
                    core::LspPosition{call_line, static_cast<int>(add_col)});
  client.hover(core::from_path(source), core::LspPosition{0, static_cast<int>(def_col + 1)});
  client.references(core::from_path(source), core::LspPosition{0, static_cast<int>(def_col + 1)});
  client.completion(core::from_path(source), core::LspPosition{value_line, 9});
  for (int i = 0; i < 500 && !(have_definition && have_hover && have_references && have_completion);
       ++i) {
    client.pump();
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
  }
  check(have_definition && definition.range.start.line == 0,
        "真实 pylsp：跳转到 add 的定义");
  check(have_hover && hover.find("add") != std::string::npos,
        "真实 pylsp：悬停显示 add 的签名");
  check(have_references && references.size() >= 2,
        "真实 pylsp：引用包含定义与调用点");
  bool has_value = false;
  for (const auto& item : completions)
    if (item.label == "value") has_value = true;
  check(have_completion && has_value, "真实 pylsp：补全列表包含局部变量 value");
  client.stop();
  platform::remove_tree(core::from_path(project));
}

void test_real_missing_tool_diagnostics(const fs::path& root) {
  std::string python = test_python_command();
  if (python.empty()) python = std::string(core::shell::kPython);
  const fs::path project = root / "real-missing-tools";
  const fs::path venv = project / ".venv-real";
  std::error_code ec;
  fs::create_directories(project, ec);
  const platform::ExecResult made = platform::exec(
      core::shell::quote(python) + " -m venv --without-pip " +
      core::shell::quote(core::from_path(venv)));
#ifdef _WIN32
  const fs::path venv_python = venv / "Scripts" / "python.exe";
#else
  const fs::path venv_python = venv / "bin" / "python";
#endif
  if (made.code != 0 || !fs::exists(venv_python)) {
    std::printf("SKIP 无法创建 --without-pip 真实 venv，跳过缺工具诊断回归\n");
    return;
  }
  const fs::path source = project / "main.py";
  write_file(source, "value = 1\n");
  core::Json settings = core::Json::object();
  settings.set("python.defaultInterpreterPath",
               core::Json(core::from_path(fs::absolute(venv_python).lexically_normal())));
  write_file(project / ".vscode" / "settings.json", settings.dump());
  const auto real_checker = [](const std::string& name) {
    return platform::exec(name + " --version").code == 0;
  };
  const bool path_pylsp = platform::exec("pylsp --version").code == 0;
  {
    core::LspClient client;
    client.attach(std::make_unique<platform::Subprocess>());
    ui::Workspace workspace(ui::Theme{});
    workspace.set_metrics(8, 16, 20, 15);
    workspace.resize(1280, 860);
    // 该段专测显式 pylsp 后端的真实回退提示，不走 auto。
    write_file(project / ".quanta" / "settings.json", R"({"python_lsp":"pylsp"})");
    workspace.tool_checker = real_checker;
    workspace.set_lsp_servers(nullptr, &client);
    workspace.open_folder(project.string());
    workspace.open_path(source.string());
    workspace.lsp_tick();
    const std::string toasts = wide_toast_text(workspace);
    if (path_pylsp) {
      check(client.running() && toasts.find("回退系统 pylsp") != std::string::npos,
            "真实 venv 缺 pylsp 时回退 PATH pylsp 并提示安装建议");
    } else {
      check(!client.running() &&
                toasts.find("Python 语言服务器不可用") != std::string::npos &&
                toasts.find("pip install python-lsp-server") != std::string::npos,
            "真实 venv 缺 pylsp 且 PATH 无 pylsp 时给出可操作提示且不启动");
    }
    client.stop();
  }
  {
    core::DapClient dap;
    dap.attach(std::make_unique<platform::Subprocess>());
    ui::Workspace workspace(ui::Theme{});
    workspace.set_metrics(8, 16, 20, 15);
    workspace.resize(1280, 860);
    workspace.set_dap_client(&dap);
    workspace.tool_checker = real_checker;
    workspace.open_folder(project.string());
    workspace.open_path(source.string());
    ui::KeyEvent start;
    start.key = ui::Key::F5;
    workspace.key(start);
    PositionPainter panel_view;
    workspace.draw(panel_view);
    check(!workspace.debugging() && !dap.running() &&
              painter_has_text(panel_view, "未安装 debugpy") &&
              painter_has_text(panel_view, "-m pip install debugpy") &&
              painter_has_text(panel_view, "python.defaultInterpreterPath"),
          "真实 venv 缺 debugpy 时 F5 中止启动并在面板给出安装与解释器配置提示");
  }
}

void test_long_path_tree_listing(const fs::path& root) {
  std::error_code ec;
  const std::string long_dir = core::from_path(root) + "/" + std::string(240, 'M');
  fs::create_directories(core::io_path(long_dir), ec);
  check(!ec, "长路径目录可创建（文件树场景）");
  if (ec) {
    platform::remove_tree(long_dir);
    return;
  }
  check(core::write_all(long_dir + "/child.txt", "x"), "长路径目录里能写文件");
  const core::FsNode node = core::fs_root(long_dir);
  bool found = false;
  for (const core::FsNode& child : node.children)
    if (child.name == "child.txt" && !child.dir) found = true;
  check(found, "文件树能列出超长路径目录内容");
  check(platform::remove_tree(long_dir), "remove_tree 能清理长路径目录");
}

void test_cursor_history_cjk_column(const fs::path& root) {
  const fs::path file = root / "cursor-history.txt";
  write_file(file, "中文 abc\n第二行\n");
  ui::Workspace workspace(ui::Theme{});
  workspace.set_metrics(8, 16, 20, 15);
  workspace.resize(1280, 860);
  workspace.open_path(file.string());
  constexpr size_t kLineEnd = 10;  // 「中文 abc」= 6 + 1 + 3 字节
  ui::KeyEvent end;
  end.key = ui::Key::End;
  workspace.key(end);
  check(workspace.caret_offset() == kLineEnd, "End 后光标在中文行行尾");
  workspace.remember_cursor();
  ui::KeyEvent home;
  home.key = ui::Key::Home;
  workspace.key(home);
  check(workspace.caret_offset() == 0, "Home 回到行首");
  workspace.cursor_undo();
  check(workspace.caret_offset() == kLineEnd,
        "返回上一位置按字节列恢复，中文行不会再错位到行中");
}

void test_find_debounce_large_file(const fs::path& root) {
  const fs::path file = root / "large-find.txt";
  std::string body;
  body.reserve(340 * 1024);
  while (body.size() < 320 * 1024) body += "needle filler line\n";
  write_file(file, body);
  ui::Workspace workspace(ui::Theme{});
  workspace.set_metrics(8, 16, 20, 15);
  workspace.resize(1280, 860);
  workspace.open_path(file.string());
  ui::KeyEvent open_find;
  open_find.ctrl = true;
  open_find.code = 'f';
  workspace.key(open_find);
  workspace.text("needle");
  const auto has_count_status = [&workspace] {
    PositionPainter painter;
    workspace.draw(painter);
    for (const auto& entry : painter.entries) {
      const std::string& text = entry.text;
      const size_t slash = text.find('/');
      if (slash == std::string::npos || slash == 0 || slash + 1 >= text.size()) continue;
      bool digits = true;
      for (size_t i = 0; i < text.size() && digits; ++i)
        if (i != slash && (text[i] < '0' || text[i] > '9')) digits = false;
      if (digits) return true;
    }
    return false;
  };
  check(!has_count_status(), "大文件查找输入后先防抖，不立即全量扫描");
  std::this_thread::sleep_for(std::chrono::milliseconds(130));
  workspace.lsp_tick();
  check(has_count_status(), "防抖到期后给出命中计数");
}

void test_find_replace_after_undo(const fs::path& root) {
  const fs::path file = root / "find-stale.txt";
  write_file(file, "foo foo\n");
  ui::Workspace workspace(ui::Theme{});
  workspace.set_metrics(8, 16, 20, 15);
  workspace.resize(1280, 860);
  workspace.open_path(file.string());
  workspace.text("abc");  // 先制造一步可撤销的编辑
  ui::KeyEvent open_replace;
  open_replace.ctrl = true;
  open_replace.code = 'h';
  workspace.key(open_replace);
  workspace.text("foo");
  ui::KeyEvent tab;
  tab.key = ui::Key::Tab;
  workspace.key(tab);
  workspace.text("bar");
  // 查找栏开着时撤销前面的插入：命中表记录的旧偏移全部失效。
  ui::KeyEvent undo;
  undo.ctrl = true;
  undo.code = 'z';
  workspace.key(undo);
  check(read_file(file) == "foo foo\n", "未保存的插入还没有写盘");
  PositionPainter painter;
  workspace.draw(painter);
  bool clicked = false;
  for (const auto& entry : painter.entries) {
    if (entry.text != "替换") continue;
    workspace.mouse_down(entry.x + 2,
                         entry.baseline - painter.ascent() + painter.line_height() / 2, false);
    clicked = true;
    break;
  }
  check(clicked, "查找栏渲染出替换按钮");
  save(workspace);
  const std::string after = read_file(file);
  check(after == "foo bar\n" || after == "bar foo\n",
        "命中偏移失效后替换落在真实匹配上，而不是按旧偏移改坏正文");
  check(after.find("foo") != std::string::npos, "替换没有波及无关文本");
}

void test_ctrl_k_chord_does_not_leak(const fs::path& root) {
  const fs::path file = root / "chord.txt";
  write_file(file, "abc\n");
  ui::Workspace workspace(ui::Theme{});
  workspace.set_metrics(8, 16, 20, 15);
  workspace.resize(1280, 860);
  workspace.open_path(file.string());
  ui::KeyEvent k;
  k.ctrl = true;
  k.code = 'k';
  workspace.key(k);
  ui::KeyEvent f6;
  f6.key = ui::Key::F6;
  workspace.key(f6);  // 走一条早退分支，旧实现会把 chord 留到下一次按键
  ui::KeyEvent f;
  f.ctrl = true;
  f.code = 'f';
  workspace.key(f);
  // 查找栏真的打开时，随后输入的字符进查询框；组合前缀残留则不会打开查找。
  workspace.text("QQQ");
  ui::KeyEvent escape;
  escape.key = ui::Key::Escape;
  workspace.key(escape);
  save(workspace);
  check(read_file(file).find("QQQ") == std::string::npos,
        "Ctrl+K 后按 F6 不会让下一次 Ctrl+F 误触组合命令");
}

void test_sidebar_search_escape_returns_to_editor(const fs::path& root) {
  const fs::path file = root / "search-esc.txt";
  write_file(file, "hello\n");
  ui::Workspace workspace(ui::Theme{});
  workspace.set_metrics(8, 16, 20, 15);
  workspace.resize(1280, 860);
  workspace.open_path(file.string());
  ui::KeyEvent search;
  search.ctrl = true;
  search.shift = true;
  search.code = 'f';
  workspace.key(search);
  ui::KeyEvent escape;
  escape.key = ui::Key::Escape;
  workspace.key(escape);
  workspace.text("Z");
  save(workspace);
  check(read_file(file).find('Z') != std::string::npos,
        "Esc 关闭侧栏搜索后键盘焦点回到编辑器");
}

void test_repl_focus_scoped_to_input(const fs::path& root) {
  const fs::path file = root / "repl-focus.txt";
  write_file(file, "abc\n");
  RecordingProcessHost repl;
  ui::Workspace workspace(ui::Theme{});
  workspace.set_metrics(8, 16, 20, 15);
  workspace.resize(1280, 860);
  workspace.set_repl_host(&repl);
  workspace.open_path(file.string());
  workspace.toggle_repl();
  check(workspace.repl_active(), "显式打开 REPL");
  workspace.text("Z");
  ui::KeyEvent enter;
  enter.key = ui::Key::Enter;
  workspace.key(enter);
  check(repl.input.find('Z') != std::string::npos,
        "显式打开 REPL 后按键进入 REPL 输入");
  // 点击编辑区：焦点必须还给编辑器，之后的键入不能再被 REPL 吞掉。
  workspace.mouse_down(700, 300, false);
  workspace.text("Y");
  save(workspace);
  check(read_file(file).find('Y') != std::string::npos && repl.input.find('Y') == std::string::npos,
        "点击编辑区后输入进入文档而不是 REPL");
  // 发送到 REPL 不应抢焦点。
  ui::KeyEvent send;
  send.ctrl = true;
  send.alt = true;
  send.key = ui::Key::Enter;
  workspace.key(send);
  workspace.text("Q");
  save(workspace);
  check(read_file(file).find('Q') != std::string::npos && repl.input.find('Q') == std::string::npos,
        "发送到 REPL 后编辑器仍持有键盘焦点");
}

void test_project_build_command(const fs::path& root) {
  const fs::path cmake_project = root / "build-project";
  write_file(cmake_project / "CMakeLists.txt", "project(demo)\n");
  RecordingProcessHost process;
  ui::Workspace workspace(ui::Theme{});
  workspace.set_metrics(8, 16, 20, 15);
  workspace.resize(1280, 860);
  workspace.set_process_host(&process);
  workspace.open_folder(cmake_project.string());
  ui::KeyEvent f7;
  f7.key = ui::Key::F7;
  workspace.key(f7);
  check(process.commands.size() == 1 &&
            process.commands.front().find("cmake -S ") != std::string::npos &&
            process.commands.front().find("cmake --build ") != std::string::npos,
        "F7 在 CMake 工程里启动项目构建");
  process.exit_code = 0;
  process.alive = false;
  workspace.poll_process();
  ToastPainter toast;
  workspace.draw(toast);
  bool success_noted = false;
  for (const std::string& text : toast.texts)
    if (text.find("构建成功") != std::string::npos) success_noted = true;
  check(success_noted, "构建进程退出码 0 时给出成功提示");

  // 清理重建：已有 build/CMakeCache.txt 时走 --clean-first。
  write_file(cmake_project / "build" / "CMakeCache.txt", "CMAKE_GENERATOR:INTERNAL=Ninja\n");
  RecordingProcessHost rebuild;
  ui::Workspace rebuild_ws(ui::Theme{});
  rebuild_ws.set_process_host(&rebuild);
  rebuild_ws.open_folder(cmake_project.string());
  ui::KeyEvent ctrl_f7;
  ctrl_f7.key = ui::Key::F7;
  ctrl_f7.ctrl = true;
  rebuild_ws.key(ctrl_f7);
  check(rebuild.commands.size() == 1 &&
            rebuild.commands.front().find("--clean-first") != std::string::npos,
        "Ctrl+F7 清理并重新构建已配置的 CMake 工程");

  const fs::path plain = root / "build-project-empty";
  write_file(plain / "readme.txt", "nothing\n");
  RecordingProcessHost none;
  ui::Workspace empty_ws(ui::Theme{});
  empty_ws.set_metrics(8, 16, 20, 15);
  empty_ws.resize(1280, 860);
  empty_ws.set_process_host(&none);
  empty_ws.open_folder(plain.string());
  ui::KeyEvent build;
  build.key = ui::Key::F7;
  empty_ws.key(build);
  PositionPainter painter;
  empty_ws.draw(painter);
  bool hint = false;
  for (const auto& entry : painter.entries)
    if (entry.text.find("CMakeLists.txt") != std::string::npos) hint = true;
  check(none.commands.empty() && hint, "没有构建文件时 F7 明确提示而不是静默无反应");

  const fs::path make_project = root / "build-project-make";
  write_file(make_project / "Makefile", "all:\n\ttrue\n");
  RecordingProcessHost make_proc;
  ui::Workspace make_ws(ui::Theme{});
  make_ws.set_process_host(&make_proc);
  make_ws.open_folder(make_project.string());
  make_ws.key(build);
  check(make_proc.commands.size() == 1 &&
            make_proc.commands.front().find("make -C ") != std::string::npos,
        "F7 在 Makefile 工程里启动 make");
}

void test_launch_config_generation(const fs::path& root) {
  const fs::path project = root / "launch-config-generate";
  write_file(project / "CMakeLists.txt",
             "cmake_minimum_required(VERSION 3.16)\nproject(demo)\n"
             "add_executable(demo demo.cpp)\n");
  write_file(project / "demo.cpp", "int main() { return 0; }\n");
  write_file(project / "demo.py", "print('demo')\n");
  ui::Workspace workspace(ui::Theme{});
  workspace.set_metrics(8, 16, 20, 15);
  workspace.resize(1280, 860);
  workspace.open_folder(project.string());
  workspace.open_path((project / "demo.py").string());
  workspace.add_build_launch_config();
  const std::string lists =
      core::from_path(fs::absolute(project / "CMakeLists.txt").lexically_normal());
  const std::string build =
      core::from_path(fs::absolute(project / "build").lexically_normal());
  core::LaunchLoadResult doc = core::load_launch_config(project.string());
  bool has_cpp = false;
  bool has_python = false;
  std::string cpp_name;
  for (const auto& cfg : doc.configs) {
    if (cfg.is_cpp()) {
      has_cpp = cfg.target == "demo" &&
                cfg.cmake_lists.find("CMakeLists.txt") != std::string::npos &&
                cfg.program.find("cmake.launchTargetPath") != std::string::npos;
      cpp_name = cfg.name;
    }
    if (cfg.is_python())
      has_python = cfg.program.find("demo.py") != std::string::npos;
  }
  check(doc.exists && doc.ok && doc.configs.size() == 2 && has_cpp && has_python,
        "add_build_launch_config 一次生成 C++ 与 Python 配置");
  check(workspace.active_cmake_lists() == lists && workspace.active_build_dir() == build &&
            !workspace.active_cpp_config().empty() &&
            workspace.active_cpp_config() == cpp_name,
        "生成配置后同步 active 构建上下文");
  PositionPainter painter;
  workspace.draw(painter);
  const std::string toasts = wide_toast_text(workspace);
  check(painter_has_text(painter, "已写入") && painter_has_text(painter, "launch.json") &&
            toasts.find("已写入") != std::string::npos,
        "生成配置后在输出面板与通知显示写入路径");

  // 重复生成：去重并保留用户手动加的未知字段。
  std::string launch_text = read_file(project / ".quanta" / "launch.json");
  const std::string anchor = "\"target\": \"demo\"";
  const size_t at = launch_text.find(anchor);
  check(at != std::string::npos, "生成的 C++ 配置包含 target 字段");
  if (at != std::string::npos)
    launch_text.insert(at + anchor.size(), ",\n      \"customKeep\": \"yes\"");
  write_file(project / ".quanta" / "launch.json", launch_text);
  workspace.add_build_launch_config();
  doc = core::load_launch_config(project.string());
  check(doc.ok && doc.configs.size() == 2 &&
            read_file(project / ".quanta" / "launch.json").find("customKeep") !=
                std::string::npos,
        "重复生成配置会去重并保留已有字段");

  // 活动 demo.py 更新已有配置而不重复；新的 .py 追加一条。
  workspace.open_path((project / "demo.py").string());
  workspace.add_python_launch_config();
  doc = core::load_launch_config(project.string());
  check(doc.ok && doc.configs.size() == 2 &&
            read_file(project / ".quanta" / "launch.json").find("customKeep") !=
                std::string::npos,
        "add_python_launch_config 更新已有 demo.py 配置而不重复");
  const fs::path other = project / "other.py";
  write_file(other, "print('other')\n");
  workspace.open_path(other.string());
  workspace.add_python_launch_config();
  doc = core::load_launch_config(project.string());
  bool other_python = false;
  for (const auto& cfg : doc.configs)
    if (cfg.is_python() && cfg.program.find("other.py") != std::string::npos)
      other_python = true;
  check(doc.ok && doc.configs.size() == 3 && other_python,
        "add_python_launch_config 为新的活动 .py 追加配置");

  const fs::path other_project = root / "launch-config-other";
  write_file(other_project / "keep.txt", "x\n");
  workspace.open_folder(other_project.string());
  check(workspace.active_cmake_lists().empty() && workspace.active_build_dir().empty() &&
            workspace.active_cpp_config().empty(),
        "切换工作区清空 active 构建上下文");

  const fs::path empty = root / "launch-config-empty";
  write_file(empty / "readme.txt", "nothing\n");
  ui::Workspace empty_ws(ui::Theme{});
  empty_ws.set_metrics(8, 16, 20, 15);
  empty_ws.resize(1280, 860);
  empty_ws.open_folder(empty.string());
  empty_ws.add_cpp_launch_config();
  PositionPainter error_view;
  empty_ws.draw(error_view);
  check(!fs::exists(empty / ".quanta" / "launch.json") &&
            !fs::exists(empty / ".vscode" / "launch.json") &&
            painter_has_text(error_view, "新增调试配置失败") &&
            wide_toast_text(empty_ws).find("新增调试配置失败") != std::string::npos,
        "找不到 CMakeLists 时明确报错且不写 launch.json");

  const fs::path python_only = root / "launch-config-python-only";
  write_file(python_only / "script.py", "print('script')\n");
  ui::Workspace python_ws(ui::Theme{});
  python_ws.set_metrics(8, 16, 20, 15);
  python_ws.resize(1280, 860);
  python_ws.open_folder(python_only.string());
  python_ws.open_path((python_only / "script.py").string());
  python_ws.add_build_launch_config();
  const core::LaunchLoadResult python_doc = core::load_launch_config(python_only.string());
  check(python_doc.ok && python_doc.configs.size() == 1 &&
            python_doc.configs.front().is_python() &&
            python_doc.configs.front().program.find("script.py") != std::string::npos &&
            python_ws.active_cmake_lists().empty(),
        "没有 CMakeLists 时 add_build_launch_config 仅生成 Python 配置");

  const fs::path scan = root / "python-scan";
  write_file(scan / "a.py", "print('a')\n");
  write_file(scan / "b.py", "print('b')\n");
  write_file(scan / "build" / "ignored.py", "print('ignored')\n");
  ui::Workspace scan_ws(ui::Theme{});
  scan_ws.set_metrics(8, 16, 20, 15);
  scan_ws.resize(1280, 860);
  scan_ws.open_folder(scan.string());
  scan_ws.add_python_launch_config();
  PositionPainter python_picker;
  scan_ws.draw(python_picker);
  check(painter_has_exact(python_picker, "a.py") && painter_has_exact(python_picker, "b.py") &&
            !painter_has_exact(python_picker, "ignored.py"),
        "工作区扫描生成 Python 配置时跳过 build 并列出 .py Picker");
  ui::KeyEvent enter;
  enter.key = ui::Key::Enter;
  scan_ws.key(enter);
  const core::LaunchLoadResult scan_doc = core::load_launch_config(scan.string());
  check(scan_doc.ok && !scan_doc.configs.empty() && scan_doc.configs.front().is_python() &&
            scan_doc.configs.front().program.find("a.py") != std::string::npos,
        "Python Picker 选中后写入 launch.json 配置");
}

void test_launch_config_target_selection(const fs::path& root) {
  // 多目标 CMakeLists：Picker 选 target 后写入对应配置。
  const fs::path project = root / "launch-config-multi-target";
  write_file(project / "CMakeLists.txt",
             "add_executable(alpha alpha.cpp)\nadd_executable(beta beta.cpp)\n");
  write_file(project / "alpha.cpp", "int main() { return 0; }\n");
  write_file(project / "beta.cpp", "int main() { return 0; }\n");
  ui::Workspace workspace(ui::Theme{});
  workspace.set_metrics(8, 16, 20, 15);
  workspace.resize(1280, 860);
  workspace.open_folder(project.string());
  workspace.open_path((project / "alpha.cpp").string());
  workspace.add_cpp_launch_config((project / "CMakeLists.txt").string());
  PositionPainter picker_view;
  workspace.draw(picker_view);
  check(painter_has_exact(picker_view, "alpha") && painter_has_exact(picker_view, "beta"),
        "多目标 CMakeLists 新增 C++ 配置时弹出 target Picker");
  ui::KeyEvent down;
  down.key = ui::Key::Down;
  workspace.key(down);
  ui::KeyEvent enter;
  enter.key = ui::Key::Enter;
  workspace.key(enter);
  const core::LaunchLoadResult doc = core::load_launch_config(project.string());
  bool beta_target = false;
  for (const auto& cfg : doc.configs)
    if (cfg.is_cpp() && cfg.target == "beta") beta_target = true;
  check(doc.ok && doc.configs.size() == 1 && beta_target &&
            workspace.active_cpp_config() == "C++: beta (Debug)",
        "Picker 选择 target 后只写入对应 C++ 配置并同步上下文，不夹带 Python 配置");

  // 多 CMakeLists workspace：select_cpp_build_target 列出配置 + 未配置工程，选择后 F7 构建正确目录。
  const fs::path targets = root / "build-targets";
  write_file(targets / "a" / "CMakeLists.txt", "add_executable(one one.cpp)\n");
  write_file(targets / "a" / "one.cpp", "int main() { return 0; }\n");
  write_file(targets / "b" / "CMakeLists.txt", "add_executable(two two.cpp)\n");
  write_file(targets / "b" / "two.cpp", "int main() { return 0; }\n");
  write_file(targets / ".vscode" / "launch.json", R"({
    "configurations": [{
      "name": "DemoA",
      "type": "cppdbg",
      "program": "${command:cmake.launchTargetPath}",
      "cmakeLists": "${workspaceFolder}/a/CMakeLists.txt",
      "buildDirectory": "${workspaceFolder}/out-a",
      "target": "one"
    }]
  })");
  const std::string a_dir =
      core::from_path(fs::absolute(targets / "a").lexically_normal());
  const std::string a_lists =
      core::from_path(fs::absolute(targets / "a" / "CMakeLists.txt").lexically_normal());
  const std::string b_lists =
      core::from_path(fs::absolute(targets / "b" / "CMakeLists.txt").lexically_normal());
  const std::string a_build =
      core::from_path(fs::absolute(targets / "out-a").lexically_normal());
  const std::string b_build =
      core::from_path(fs::absolute(targets / "b" / "build").lexically_normal());
  RecordingProcessHost process;
  ui::Workspace build_ws(ui::Theme{});
  build_ws.set_metrics(8, 16, 20, 15);
  build_ws.resize(1280, 860);
  build_ws.set_process_host(&process);
  build_ws.open_folder(targets.string());
  build_ws.select_cpp_build_target();
  PositionPainter list_view;
  build_ws.draw(list_view);
  check(painter_has_exact(list_view, "DemoA") &&
            painter_has_exact(list_view, "b/CMakeLists.txt") &&
            !painter_has_exact(list_view, "a/CMakeLists.txt"),
        "选择构建目标列出 launch.json 配置与未配置的 CMake 工程");
  build_ws.key(enter);
  check(build_ws.active_cpp_config() == "DemoA" && build_ws.active_cmake_lists() == a_lists &&
            build_ws.active_build_dir() == a_build,
        "选择配置项同步 active_cpp_config 与自定义 buildDirectory");
  ui::KeyEvent f7;
  f7.key = ui::Key::F7;
  build_ws.key(f7);
  check(process.commands.size() == 1 &&
            process.commands.front().find("cmake -S ") != std::string::npos &&
            process.commands.front().find(a_dir) != std::string::npos &&
            process.commands.front().find(a_build) != std::string::npos,
        "F7 按所选 C++ 配置的 CMakeLists 与构建目录构建");
  process.exit_code = 0;
  process.alive = false;
  build_ws.poll_process();
  build_ws.select_cpp_build_target();
  ui::KeyEvent down_b;
  down_b.key = ui::Key::Down;
  build_ws.key(down_b);
  build_ws.key(enter);
  check(build_ws.active_cmake_lists() == b_lists && build_ws.active_build_dir() == b_build &&
            build_ws.active_cpp_config().empty(),
        "选择未配置的 CMake 工程设为当前构建目标");
  write_file(targets / "b" / "build" / "CMakeCache.txt", "CMAKE_GENERATOR:INTERNAL=Ninja\n");
  ui::KeyEvent ctrl_f7;
  ctrl_f7.key = ui::Key::F7;
  ctrl_f7.ctrl = true;
  build_ws.key(ctrl_f7);
  check(process.commands.size() == 2 &&
            process.commands.back().find("--clean-first") != std::string::npos &&
            process.commands.back().find(b_build) != std::string::npos,
        "Ctrl+F7 清理重建所选子工程的构建目录");
}

void test_cmake_status_bar_sync(const fs::path& root) {
  const fs::path project = root / "cmake-sb";
  write_file(project / "CMakeLists.txt",
             "cmake_minimum_required(VERSION 3.16)\nproject(demo)\n"
             "add_executable(demo demo.cpp)\nadd_executable(tool tool.cpp)\n");
  write_file(project / "demo.cpp", "int main() { return 0; }\n");
  write_file(project / "tool.cpp", "int main() { return 0; }\n");
  write_file(project / ".quanta" / "launch.json", R"JSON({
    "configurations": [
      {"name": "Python main", "type": "debugpy", "program": "${workspaceFolder}/main.py"},
      {
        "name": "C++: demo (Debug)",
        "type": "cppdbg",
        "program": "${command:cmake.launchTargetPath}",
        "cmakeLists": "${workspaceFolder}/CMakeLists.txt",
        "buildDirectory": "${workspaceFolder}/build",
        "target": "demo",
        "buildTarget": "ALL",
        "buildType": "Debug",
        "preLaunchTask": "build",
        "args": ["--flag"],
        "env": {"FOO": "bar"}
      }
    ]
  })JSON");
  RecordingProcessHost process;
  ui::Workspace workspace(ui::Theme{});
  workspace.set_metrics(8, 16, 20, 15);
  workspace.resize(1280, 860);
  workspace.set_process_host(&process);
  workspace.open_folder(project.string());
  workspace.open_path((project / "demo.cpp").string());
  const auto shown_exact = [&](const std::string& text) {
    PositionPainter painter;
    workspace.draw(painter);
    return painter_has_exact(painter, text);
  };
  const auto click_text = [&](const std::string& label) {
    PositionPainter painter;
    workspace.draw(painter);
    for (const auto& entry : painter.entries) {
      if (entry.text != label) continue;
      workspace.mouse_down(entry.x + 1,
                           entry.baseline - painter.ascent() + painter.line_height() / 2,
                           false);
      return true;
    }
    return false;
  };
  const auto finish_build = [&] {
    process.exit_code = 0;
    process.alive = false;
    workspace.poll_process();
  };
  const auto cpp_config = [&](const fs::path& dir) {
    const core::LaunchLoadResult doc = core::load_launch_config(dir.string());
    for (const auto& cfg : doc.configs)
      if (cfg.is_cpp()) return cfg;
    return core::LaunchConfig{};
  };

  check(shown_exact("CMake: cmake-sb") && shown_exact("构建: ALL") &&
            shown_exact("调试: demo") && shown_exact("类型: Debug"),
        "CMake 状态栏显示工程/构建目标/调试目标/构建类型");
  check(shown_exact("Ln 1, Col 1") && shown_exact("UTF-8    LF    C++"),
        "CMake 状态栏下现有 Ln/Col 与编码行语言仍显示");

  // 类型段：Debug -> Release -> Debug，写回 buildType 并保留其它字段。
  check(click_text("类型: Debug"), "点击状态栏类型段打开菜单");
  PositionPainter type_menu;
  workspace.draw(type_menu);
  check(painter_has_exact(type_menu, "Release") &&
            painter_has_exact(type_menu, "RelWithDebInfo") &&
            painter_has_exact(type_menu, "MinSizeRel"),
        "类型菜单列出四种构建类型");
  check(click_text("Release") && shown_exact("类型: Release"),
        "选择 Release 后状态栏立即显示 Release");
  {
    const core::LaunchLoadResult doc = core::load_launch_config(project.string());
    check(doc.ok && doc.configs.size() == 2, "类型切换保留其它配置");
    const core::LaunchConfig cfg = cpp_config(project);
    check(cfg.build_type == "Release" && cfg.target == "demo" &&
              cfg.build_target == "ALL" &&
              cfg.program == "${command:cmake.launchTargetPath}" &&
              cfg.pre_launch_task == "build" && cfg.args.size() == 1 &&
              cfg.args.front() == "--flag" && cfg.env.size() == 1 &&
              cfg.env.front().first == "FOO" && cfg.env.front().second == "bar",
          "类型切换写回 buildType 并保留目标/前置任务/参数/环境");
  }
  ui::KeyEvent f7;
  f7.key = ui::Key::F7;
  workspace.key(f7);
  check(process.commands.size() == 1 &&
            process.commands.back().find("--config " + core::shell::quote("Release")) !=
                std::string::npos,
        "F7 构建命令使用状态栏选择的 buildType");
  finish_build();
  check(click_text("类型: Release") && click_text("Debug") && shown_exact("类型: Debug"),
        "类型菜单可切回 Debug");
  check(cpp_config(project).build_type == "Debug", "切回 Debug 写回 launch.json");

  // 构建段：ALL -> demo -> ALL，F7 命令随 buildTarget 变化。
  check(click_text("构建: ALL"), "点击状态栏构建段打开菜单");
  PositionPainter build_menu;
  workspace.draw(build_menu);
  check(painter_has_exact(build_menu, "demo") && painter_has_exact(build_menu, "tool"),
        "构建目标菜单列出可执行 target");
  check(click_text("demo") && shown_exact("构建: demo"),
        "选择 demo 后状态栏显示构建目标 demo");
  check(cpp_config(project).build_target == "demo", "选择构建目标写回 buildTarget");
  workspace.key(f7);
  check(process.commands.size() == 2 &&
            process.commands.back().find("--target " + core::shell::quote("demo")) !=
                std::string::npos &&
            process.commands.back().find("--config " + core::shell::quote("Debug")) !=
                std::string::npos,
        "F7 命令带 --target 'demo' 与 --config 'Debug'");
  finish_build();
  check(click_text("构建: demo") && click_text("ALL") && shown_exact("构建: ALL"),
        "构建目标菜单选择 ALL");
  check(cpp_config(project).build_target == "ALL", "选择 ALL 写回 buildTarget");
  workspace.key(f7);
  check(process.commands.size() == 3 &&
            process.commands.back().find("--target") == std::string::npos &&
            process.commands.back().find("--config " + core::shell::quote("Debug")) !=
                std::string::npos,
        "构建目标为 ALL 时 F7 命令不带 --target");
  finish_build();

  // 调试段：demo -> tool，自动配置名跟随，program 仍指向命令变量。
  check(click_text("调试: demo"), "点击状态栏调试段打开菜单");
  PositionPainter debug_menu;
  workspace.draw(debug_menu);
  check(painter_has_exact(debug_menu, "demo") && painter_has_exact(debug_menu, "tool"),
        "调试目标菜单列出可执行 target");
  check(click_text("tool") && shown_exact("调试: tool"),
        "选择 tool 后状态栏显示调试目标 tool");
  {
    const core::LaunchLoadResult doc = core::load_launch_config(project.string());
    bool renamed = false;
    for (const auto& cfg : doc.configs) {
      if (!cfg.is_cpp()) continue;
      renamed = cfg.name == "C++: tool (Debug)" && cfg.target == "tool" &&
                cfg.program == "${command:cmake.launchTargetPath}" &&
                cfg.pre_launch_task == "build";
    }
    check(renamed && workspace.active_cpp_config() == "C++: tool (Debug)",
          "切换调试目标后自动改名并同步 active 配置");
  }

  // JSON -> 状态栏：外部改写保存后，重绘即反映新值。
  write_external(project / ".quanta" / "launch.json", R"JSON({
    "configurations": [
      {"name": "Python main", "type": "debugpy", "program": "${workspaceFolder}/main.py"},
      {
        "name": "C++: tool (Debug)",
        "type": "cppdbg",
        "program": "${command:cmake.launchTargetPath}",
        "cmakeLists": "${workspaceFolder}/CMakeLists.txt",
        "buildDirectory": "${workspaceFolder}/build",
        "target": "tool",
        "buildTarget": "demo",
        "buildType": "RelWithDebInfo"
      }
    ]
  })JSON");
  check(shown_exact("构建: demo") && shown_exact("调试: tool") &&
            shown_exact("类型: RelWithDebInfo"),
        "外部修改 launch.json 后状态栏刷新为新值");

  // 状态栏悬停、点击既有段落与窄窗口布局不重叠。
  {
    PositionPainter painter;
    workspace.draw(painter);
    for (const auto& entry : painter.entries) {
      if (entry.text != "类型: RelWithDebInfo") continue;
      workspace.mouse_move(entry.x + 2,
                           entry.baseline - painter.ascent() + painter.line_height() / 2);
      break;
    }
  }
  check(click_text("Ln 1, Col 1"), "CMake 状态栏存在时 Ln/Col 仍可点击");
  PositionPainter goto_view;
  workspace.draw(goto_view);
  check(painter_has_text(goto_view, "跳转到行"), "Ln/Col 点击打开转到行");
  ui::KeyEvent escape;
  escape.key = ui::Key::Escape;
  workspace.key(escape);

  workspace.resize(1060, 860);
  {
    PositionPainter narrow;
    workspace.draw(narrow);
    const auto ln = std::find_if(narrow.entries.begin(), narrow.entries.end(),
                                 [](const auto& entry) { return entry.text == "Ln 1, Col 1"; });
    bool overlap = false;
    for (const auto& entry : narrow.entries) {
      if (entry.text.rfind("CMake: ", 0) != 0 && entry.text.rfind("构建: ", 0) != 0 &&
          entry.text.rfind("调试: ", 0) != 0 && entry.text.rfind("类型: ", 0) != 0)
        continue;
      if (ln != narrow.entries.end() &&
          entry.x + narrow.text_width(entry.text) > ln->x)
        overlap = true;
    }
    check(ln != narrow.entries.end() && !overlap,
          "窄窗口下 CMake 状态栏段不会覆盖 Ln/Col");
  }
  workspace.resize(1280, 860);

  // 纯 Python 工作区不显示 CMake 段落。
  const fs::path python_project = root / "py-sb";
  write_file(python_project / "main.py", "print(1)\n");
  write_file(python_project / ".quanta" / "launch.json", R"JSON({
    "configurations": [{"name": "Py", "type": "debugpy", "program": "${workspaceFolder}/main.py"}]
  })JSON");
  ui::Workspace python_ws(ui::Theme{});
  python_ws.set_metrics(8, 16, 20, 15);
  python_ws.resize(1280, 860);
  python_ws.open_folder(python_project.string());
  python_ws.open_path((python_project / "main.py").string());
  PositionPainter python_view;
  python_ws.draw(python_view);
  check(!painter_has_text(python_view, "CMake: ") && !painter_has_text(python_view, "构建: ") &&
            !painter_has_text(python_view, "调试: ") && !painter_has_text(python_view, "类型: "),
        "纯 Python 工作区状态栏不显示 CMake 段");
}

void test_cmake_status_bar_auto_config(const fs::path& root) {
  // 自动探测到 CMake 工程但还没有 C++ 配置：首次点击先建配置并引导再点。
  const fs::path project = root / "auto-sb";
  write_file(project / "CMakeLists.txt", "add_executable(auto auto.cpp)\n");
  write_file(project / "auto.cpp", "int main() { return 0; }\n");
  ui::Workspace workspace(ui::Theme{});
  workspace.set_metrics(8, 16, 20, 15);
  workspace.resize(1280, 860);
  workspace.open_folder(project.string());
  workspace.open_path((project / "auto.cpp").string());
  const auto shown_exact = [&](const std::string& text) {
    PositionPainter painter;
    workspace.draw(painter);
    return painter_has_exact(painter, text);
  };
  const auto click_text = [&](const std::string& label) {
    PositionPainter painter;
    workspace.draw(painter);
    for (const auto& entry : painter.entries) {
      if (entry.text != label) continue;
      workspace.mouse_down(entry.x + 1,
                           entry.baseline - painter.ascent() + painter.line_height() / 2,
                           false);
      return true;
    }
    return false;
  };
  check(shown_exact("CMake: auto-sb") && shown_exact("构建: ALL") &&
            shown_exact("调试: 未指定") && shown_exact("类型: Debug"),
        "仅自动探测 CMake 工程时状态栏显示默认值");
  check(click_text("类型: Debug"), "无配置时点击类型段不崩溃");
  const std::string toasts = wide_toast_text(workspace);
  PositionPainter after_ensure;
  workspace.draw(after_ensure);
  check(toasts.find("再次点击状态栏") != std::string::npos &&
            painter_has_exact(after_ensure, "调试: auto") &&
            !workspace.active_cpp_config().empty(),
        "无配置时点击段自动创建 C++ 配置并提示继续选择");
  check(click_text("类型: Debug") && click_text("Release") &&
            shown_exact("类型: Release"),
        "创建配置后可再次点击类型段切换 Release");
  {
    const core::LaunchLoadResult doc = core::load_launch_config(project.string());
    bool release = false;
    for (const auto& cfg : doc.configs)
      if (cfg.is_cpp() && cfg.target == "auto" && cfg.build_type == "Release") release = true;
    check(doc.ok && release, "自动创建的配置可继续写回 buildType");
  }

  // 多目标且无配置：点击段先弹目标 Picker，选中后写入配置并同步状态栏。
  const fs::path multi = root / "am-sb";
  write_file(multi / "CMakeLists.txt",
             "add_executable(alpha alpha.cpp)\nadd_executable(beta beta.cpp)\n");
  write_file(multi / "alpha.cpp", "int main() { return 0; }\n");
  write_file(multi / "beta.cpp", "int main() { return 0; }\n");
  ui::Workspace multi_ws(ui::Theme{});
  multi_ws.set_metrics(8, 16, 20, 15);
  multi_ws.resize(1280, 860);
  multi_ws.open_folder(multi.string());
  const auto multi_shown = [&](const std::string& text) {
    PositionPainter painter;
    multi_ws.draw(painter);
    return painter_has_exact(painter, text);
  };
  const auto multi_click = [&](const std::string& label) {
    PositionPainter painter;
    multi_ws.draw(painter);
    for (const auto& entry : painter.entries) {
      if (entry.text != label) continue;
      multi_ws.mouse_down(entry.x + 1,
                          entry.baseline - painter.ascent() + painter.line_height() / 2,
                          false);
      return true;
    }
    return false;
  };
  check(multi_shown("类型: Debug"), "多目标自动工程初始状态栏可见");
  check(multi_click("构建: ALL"), "无配置多目标工程点击构建段");
  PositionPainter picker_view;
  multi_ws.draw(picker_view);
  check(painter_has_exact(picker_view, "alpha") && painter_has_exact(picker_view, "beta"),
        "无配置多目标工程点击段弹出目标 Picker");
  ui::KeyEvent enter;
  enter.key = ui::Key::Enter;
  multi_ws.key(enter);
  PositionPainter after_pick;
  multi_ws.draw(after_pick);
  check(multi_ws.active_cpp_config() == "C++: alpha (Debug)" &&
            painter_has_exact(after_pick, "调试: alpha"),
        "Picker 选择目标后创建配置并刷新状态栏");
}

void test_cmake_status_bar_projects(const fs::path& root) {
  const fs::path multi = root / "multi-sb";
  write_file(multi / "a" / "CMakeLists.txt", "add_executable(one one.cpp)\n");
  write_file(multi / "a" / "one.cpp", "int main() { return 0; }\n");
  write_file(multi / "b" / "CMakeLists.txt", "add_executable(two two.cpp)\n");
  write_file(multi / "b" / "two.cpp", "int main() { return 0; }\n");
  write_file(multi / ".quanta" / "launch.json", R"JSON({
    "configurations": [{
      "name": "A",
      "type": "cppdbg",
      "program": "${command:cmake.launchTargetPath}",
      "cmakeLists": "${workspaceFolder}/a/CMakeLists.txt",
      "target": "one"
    }]
  })JSON");
  const std::string a_lists =
      core::from_path(fs::absolute(multi / "a" / "CMakeLists.txt").lexically_normal());
  const std::string b_lists =
      core::from_path(fs::absolute(multi / "b" / "CMakeLists.txt").lexically_normal());
  const std::string b_build =
      core::from_path(fs::absolute(multi / "b" / "build").lexically_normal());
  const std::string b_dir =
      core::from_path(fs::absolute(multi / "b").lexically_normal());
  RecordingProcessHost process;
  ui::Workspace workspace(ui::Theme{});
  workspace.set_metrics(8, 16, 20, 15);
  workspace.resize(1280, 860);
  workspace.set_process_host(&process);
  workspace.open_folder(multi.string());
  workspace.open_path((multi / "a" / "one.cpp").string());
  const auto shown_exact = [&](const std::string& text) {
    PositionPainter painter;
    workspace.draw(painter);
    return painter_has_exact(painter, text);
  };
  const auto click_text = [&](const std::string& label) {
    PositionPainter painter;
    workspace.draw(painter);
    for (const auto& entry : painter.entries) {
      if (entry.text != label) continue;
      workspace.mouse_down(entry.x + 1,
                           entry.baseline - painter.ascent() + painter.line_height() / 2,
                           false);
      return true;
    }
    return false;
  };
  check(shown_exact("CMake: a") && shown_exact("调试: one"),
        "多 CMake 工程状态栏显示当前配置对应的工程");
  check(click_text("CMake: a"), "点击 CMake 工程段打开工程菜单");
  PositionPainter menu_view;
  workspace.draw(menu_view);
  check(painter_has_exact(menu_view, "A") && painter_has_exact(menu_view, "b/CMakeLists.txt") &&
            !painter_has_exact(menu_view, "a/CMakeLists.txt"),
        "工程菜单列出已有配置与未配置工程");
  check(click_text("b/CMakeLists.txt") &&
            shown_exact("CMake: b") && shown_exact("调试: two"),
        "选择未配置工程会创建配置并切换状态栏");
  check(workspace.active_cmake_lists() == b_lists && workspace.active_build_dir() == b_build &&
            workspace.active_cpp_config() == "C++: two (Debug)",
        "选择未配置工程同步 active 上下文与自动配置名");
  ui::KeyEvent f7;
  f7.key = ui::Key::F7;
  workspace.key(f7);
  check(process.commands.size() == 1 &&
            process.commands.back().find(b_dir) != std::string::npos &&
            process.commands.back().find(b_build) != std::string::npos,
        "切换工程后 F7 构建所选目录");
  process.exit_code = 0;
  process.alive = false;
  workspace.poll_process();
  check(click_text("CMake: b") && click_text("A") &&
            shown_exact("CMake: a") && shown_exact("调试: one"),
        "工程菜单可切回已有配置");
  check(workspace.active_cmake_lists() == a_lists &&
            workspace.active_cpp_config() == "A",
        "切回已有配置只更新 active 上下文");
}

void test_cmake_status_bar_debug_target(const fs::path& root) {
  const fs::path project = root / "dbg-sb";
  write_file(project / "CMakeLists.txt",
             "add_executable(demo demo.cpp)\nadd_executable(tool tool.cpp)\n");
  write_file(project / "main.cpp", "int main() { return 0; }\n");
  write_file(project / ".quanta" / "launch.json", R"JSON({
    "configurations": [{
      "name": "C++: demo (Debug)",
      "type": "cppdbg",
      "program": "${command:cmake.launchTargetPath}",
      "cmakeLists": "${workspaceFolder}/CMakeLists.txt",
      "buildDirectory": "${workspaceFolder}/build",
      "target": "demo",
      "buildTarget": "ALL",
      "buildType": "Debug"
    }]
  })JSON");
  const fs::path build_dir = project / "build";
  fs::create_directories(build_dir);
  write_file(build_dir / core::shell::exe_name("tool"), "dummy");
  auto transport = std::make_unique<ScriptedTransport>();
  ScriptedTransport* scripted = transport.get();
  core::DapClient dap;
  dap.attach(std::move(transport));
  ui::Workspace workspace(ui::Theme{});
  workspace.set_metrics(8, 16, 20, 15);
  workspace.resize(1280, 860);
  workspace.set_dap_client(&dap);
  workspace.open_folder(project.string());
  workspace.open_path((project / "main.cpp").string());
  const auto click_text = [&](const std::string& label) {
    PositionPainter painter;
    workspace.draw(painter);
    for (const auto& entry : painter.entries) {
      if (entry.text != label) continue;
      workspace.mouse_down(entry.x + 1,
                           entry.baseline - painter.ascent() + painter.line_height() / 2,
                           false);
      return true;
    }
    return false;
  };
  check(click_text("调试: demo") && click_text("tool"), "状态栏切换调试目标为 tool");
  ui::KeyEvent start;
  start.key = ui::Key::F5;
  workspace.key(start);
  scripted->incoming += dap_frame(dap_response(1, "initialize", "{}"));
  dap.pump();
  const auto requests = dap_requests(scripted->outgoing);
  const ScriptedDapRequest* launch = last_dap_request(requests, "launch");
  const core::Json* program = launch ? launch->arguments.find("program") : nullptr;
  const std::string expected = core::from_path(
      fs::absolute(build_dir / core::shell::exe_name("tool")).lexically_normal());
  check(program && program->is_string() && program->str() == expected,
        "状态栏切换调试目标后 F5 解析新 target 路径");
  dap.stop();
}

void test_tree_cmake_context_menu(const fs::path& root) {
  const fs::path project = root / "tree-cmake";
  const fs::path lists = project / "CMakeLists.txt";
  write_file(lists, "add_executable(demo demo.cpp)\n");
  write_file(project / "demo.cpp", "int main() { return 0; }\n");
  write_file(project / "notes.txt", "notes\n");
  RecordingProcessHost process;
  ui::Workspace workspace(ui::Theme{});
  workspace.set_metrics(8, 16, 20, 15);
  workspace.resize(1280, 860);
  workspace.set_process_host(&process);
  workspace.open_folder(project.string());
  const auto right_tree = [&](const std::string& label) {
    PositionPainter painter;
    workspace.draw(painter);
    for (const auto& entry : painter.entries) {
      if (entry.text != label || entry.x >= 288) continue;
      workspace.right_click(entry.x + 1,
                            entry.baseline - painter.ascent() + painter.line_height() / 2);
      return true;
    }
    return false;
  };
  const auto click_menu = [&](const std::string& label) {
    PositionPainter painter;
    workspace.draw(painter);
    for (auto it = painter.entries.rbegin(); it != painter.entries.rend(); ++it) {
      if (it->text != label) continue;
      workspace.mouse_down(it->x + 1,
                           it->baseline - painter.ascent() + painter.line_height() / 2, false);
      return true;
    }
    return false;
  };
  const auto shown = [&](const std::string& text) {
    PositionPainter painter;
    workspace.draw(painter);
    return painter_has_text(painter, text);
  };
  ui::KeyEvent escape;
  escape.key = ui::Key::Escape;
  check(right_tree("notes.txt") && !shown("构建该项目") && shown("新建文件"),
        "非 CMakeLists 文件右键菜单不出现 CMake 项");
  workspace.key(escape);
  bool menu_ok = right_tree("CMakeLists.txt");
  PositionPainter menu_view;
  workspace.draw(menu_view);
  menu_ok = menu_ok && painter_has_text(menu_view, "构建该项目") &&
            painter_has_text(menu_view, "清理并重新构建") &&
            painter_has_text(menu_view, "设为当前 C++ 构建目标") &&
            painter_has_text(menu_view, "新增 C++ 配置…") && painter_has_text(menu_view, "新建文件");
  check(menu_ok, "CMakeLists.txt 右键菜单包含构建/清理/设为目标/新增配置");
  check(click_menu("新增 C++ 配置…"), "点击新增 C++ 配置菜单项");
  const core::LaunchLoadResult doc = core::load_launch_config(project.string());
  bool has_cpp = false;
  for (const auto& cfg : doc.configs)
    if (cfg.is_cpp() && cfg.target == "demo") has_cpp = true;
  const std::string lists_abs =
      core::from_path(fs::absolute(lists).lexically_normal());
  const std::string build_abs =
      core::from_path(fs::absolute(project / "build").lexically_normal());
  check(doc.ok && has_cpp && workspace.active_cmake_lists() == lists_abs &&
            workspace.active_build_dir() == build_abs,
        "右键新增 C++ 配置写入 launch.json 并同步构建目标");
  check(right_tree("CMakeLists.txt") && click_menu("设为当前 C++ 构建目标") &&
            workspace.active_cmake_lists() == lists_abs,
        "右键设 CMakeLists 为当前 C++ 构建目标");
  ui::KeyEvent f7;
  f7.key = ui::Key::F7;
  workspace.key(f7);
  check(process.commands.size() == 1 &&
            process.commands.front().find(project.string()) != std::string::npos &&
            process.commands.front().find("-B ") != std::string::npos,
        "右键设为目标后 F7 构建该目录");
  process.exit_code = 0;
  process.alive = false;
  workspace.poll_process();
  check(right_tree("CMakeLists.txt") && click_menu("构建该项目") &&
            process.commands.size() == 2 &&
            process.commands.back().find(project.string()) != std::string::npos,
        "右键「构建该项目」直接构建对应 CMakeLists");
  process.exit_code = 0;
  process.alive = false;
  workspace.poll_process();
  write_file(project / "build" / "CMakeCache.txt", "CMAKE_GENERATOR:INTERNAL=Ninja\n");
  check(right_tree("CMakeLists.txt") && click_menu("清理并重新构建") &&
            process.commands.size() == 3 &&
            process.commands.back().find("--clean-first") != std::string::npos &&
            process.commands.back().find(project.string()) != std::string::npos,
        "右键「清理并重新构建」生成 --clean-first 命令");
}

void test_debug_respects_launch_config_language(const fs::path& root) {
  {
    // 活动文件是 .cpp，但显式选中的是 Python 配置：必须按 Python 配置启动。
    const fs::path project = root / "debug-config-python-selected";
    const fs::path cpp = project / "main.cpp";
    const fs::path script = project / "script.py";
    write_file(cpp, "int main() { return 0; }\n");
    write_file(script, "print('script')\n");
    write_file(project / ".vscode" / "launch.json", R"({
      "configurations": [
        {"name":"C++ demo","type":"cppdbg","program":"${workspaceFolder}/app"},
        {"name":"Python script","type":"debugpy","program":"${workspaceFolder}/script.py",
         "cwd":"${workspaceFolder}/run","args":["--x","${workspaceFolderBasename}"],
         "env":{"FOO":"bar"},"stopOnEntry":true,"justMyCode":false}
      ]
    })");
    auto transport = std::make_unique<ScriptedTransport>();
    ScriptedTransport* scripted = transport.get();
    core::DapClient dap;
    dap.attach(std::move(transport));
    ui::Workspace workspace(ui::Theme{});
    workspace.set_metrics(8, 16, 20, 15);
    workspace.resize(1280, 860);
    workspace.set_dap_client(&dap);
    workspace.open_folder(project.string());
    workspace.open_path(cpp.string());
    workspace.choose_debug_configuration();
    PositionPainter picker_view;
    workspace.draw(picker_view);
    check(painter_has_exact(picker_view, "C++ demo") &&
              painter_has_exact(picker_view, "Python script"),
          "选择调试配置 Picker 列出 C++ 与 Python 配置名");
    ui::KeyEvent down;
    down.key = ui::Key::Down;
    workspace.key(down);
    ui::KeyEvent enter;
    enter.key = ui::Key::Enter;
    workspace.key(enter);
    scripted->incoming += dap_frame(dap_response(1, "initialize", "{}"));
    dap.pump();
    const auto requests = dap_requests(scripted->outgoing);
    const ScriptedDapRequest* launch = last_dap_request(requests, "launch");
    const core::Json* program = launch ? launch->arguments.find("program") : nullptr;
    const core::Json* cwd = launch ? launch->arguments.find("cwd") : nullptr;
    const core::Json* stop = launch ? launch->arguments.find("stopOnEntry") : nullptr;
    const core::Json* just = launch ? launch->arguments.find("justMyCode") : nullptr;
    const core::Json* args = launch ? launch->arguments.find("args") : nullptr;
    const core::Json* env = launch ? launch->arguments.find("env") : nullptr;
    const std::string expected_program =
        core::from_path(fs::absolute(script).lexically_normal());
    const std::string expected_cwd =
        core::from_path(fs::absolute(project / "run").lexically_normal());
    bool args_ok = false;
    bool env_ok = false;
    if (args && args->array_items() && args->array_items()->size() == 2)
      args_ok = (*args->array_items())[0].is_string() &&
                (*args->array_items())[0].str() == "--x" &&
                (*args->array_items())[1].is_string() &&
                (*args->array_items())[1].str() ==
                    core::from_path(project.filename());
    if (env && env->object_items()) {
      for (const auto& [name, value] : *env->object_items())
        if (name == "FOO" && value.is_string() && value.str() == "bar") env_ok = true;
    }
    check(scripted->command.find("-m debugpy.adapter") != std::string::npos &&
              scripted->command.find("gdb") == std::string::npos,
          "活动 .cpp 选择 Python 配置时启动 debugpy 适配器");
    check(dap.running() && workspace.debugging() && program && program->is_string() &&
              program->str() == expected_program && cwd && cwd->is_string() &&
              cwd->str() == expected_cwd && stop && stop->is_bool() &&
              stop->boolean() && just && just->is_bool() && !just->boolean() && args_ok &&
              env_ok,
          "Python 配置的 program/cwd/args/env/stopOnEntry/justMyCode 进入 DAP launch");
    dap.stop();
  }
  {
    // 活动文件是 .py，但配置明确选 cppdbg：按 C++ 配置启动，不跑单文件 g++。
    const fs::path project = root / "debug-config-cpp-selected";
    const fs::path python = project / "main.py";
    const fs::path target = project / "bin" / "app";
    write_file(python, "print('python')\n");
    write_file(target, "prebuilt\n");
    write_file(project / "CMakeLists.txt", "add_executable(app main.cpp)\n");
    write_file(project / "main.cpp", "int main() { return 0; }\n");
    write_file(project / ".vscode" / "launch.json", R"({
      "configurations": [
        {"name":"C++ demo","type":"cppdbg","program":"bin/app",
         "cmakeLists":"${workspaceFolder}/CMakeLists.txt","target":"app",
         "buildDirectory":"${workspaceFolder}/build"},
        {"name":"Python demo","type":"debugpy","program":"${workspaceFolder}/main.py"}
      ]
    })");
    auto transport = std::make_unique<ScriptedTransport>();
    ScriptedTransport* scripted = transport.get();
    core::DapClient dap;
    dap.attach(std::move(transport));
    RecordingProcessHost process;
    ui::Workspace workspace(ui::Theme{});
    workspace.set_metrics(8, 16, 20, 15);
    workspace.resize(1280, 860);
    workspace.set_process_host(&process);
    workspace.set_dap_client(&dap);
    workspace.tool_checker = [](const std::string& cmd) { return cmd == "gdb"; };
    workspace.open_folder(project.string());
    workspace.open_path(python.string());
    workspace.choose_debug_configuration();
    ui::KeyEvent enter;
    enter.key = ui::Key::Enter;
    workspace.key(enter);
    scripted->incoming += dap_frame(dap_response(1, "initialize", "{}"));
    dap.pump();
    const auto requests = dap_requests(scripted->outgoing);
    const ScriptedDapRequest* launch = last_dap_request(requests, "launch");
    const core::Json* program = launch ? launch->arguments.find("program") : nullptr;
    const core::Json* cwd = launch ? launch->arguments.find("cwd") : nullptr;
    const std::string expected_program =
        core::from_path(fs::absolute(target).lexically_normal());
    const std::string expected_cwd =
        core::from_path(fs::absolute(project).lexically_normal());
    check(process.commands.empty() && dap.running() && workspace.debugging() &&
              scripted->command.find("gdb") != std::string::npos && program &&
              program->is_string() && program->str() == expected_program && cwd &&
              cwd->is_string() && cwd->str() == expected_cwd,
          "活动 .py 选择 cppdbg 配置时按 C++ 配置启动且不触发单文件 g++");
    check(workspace.active_cmake_lists() ==
                  core::from_path(fs::absolute(project / "CMakeLists.txt").lexically_normal()) &&
              workspace.active_build_dir() ==
                  core::from_path(fs::absolute(project / "build").lexically_normal()) &&
              workspace.active_cpp_config() == "C++ demo",
          "按 C++ 配置启动时同步 active 构建上下文");
    dap.stop();
  }
  {
    // 只有 cppdbg 配置、活动 .py：仍按配置启动，program 用 launchTargetPath 解析。
    const fs::path project = root / "debug-config-cpp-only";
    const fs::path python = project / "main.py";
    const fs::path target = project / "build" / core::shell::exe_name("app");
    write_file(python, "print('python')\n");
    write_file(target, "prebuilt\n");
    write_file(project / "CMakeLists.txt", "add_executable(app main.cpp)\n");
    write_file(project / "main.cpp", "int main() { return 0; }\n");
    write_file(project / ".vscode" / "launch.json", R"({
      "configurations": [{
        "name":"C++ app","type":"cppdbg",
        "program":"${command:cmake.launchTargetPath}",
        "cmakeLists":"${workspaceFolder}/CMakeLists.txt",
        "target":"app","buildDirectory":"${workspaceFolder}/build",
        "args":["--g"],"env":{"A":"1"}
      }]
    })");
    auto transport = std::make_unique<ScriptedTransport>();
    ScriptedTransport* scripted = transport.get();
    core::DapClient dap;
    dap.attach(std::move(transport));
    RecordingProcessHost process;
    ui::Workspace workspace(ui::Theme{});
    workspace.set_metrics(8, 16, 20, 15);
    workspace.resize(1280, 860);
    workspace.set_process_host(&process);
    workspace.set_dap_client(&dap);
    workspace.tool_checker = [](const std::string& cmd) { return cmd == "gdb"; };
    workspace.open_folder(project.string());
    workspace.open_path(python.string());
    ui::KeyEvent start;
    start.key = ui::Key::F5;
    workspace.key(start);
    scripted->incoming += dap_frame(dap_response(1, "initialize", "{}"));
    dap.pump();
    const auto requests = dap_requests(scripted->outgoing);
    const ScriptedDapRequest* launch = last_dap_request(requests, "launch");
    const core::Json* program = launch ? launch->arguments.find("program") : nullptr;
    const core::Json* cwd = launch ? launch->arguments.find("cwd") : nullptr;
    const std::string expected_program =
        core::from_path(fs::absolute(target).lexically_normal());
    const std::string expected_cwd =
        core::from_path(fs::absolute(project).lexically_normal());
    check(process.commands.empty() && dap.running() &&
              scripted->command.find("gdb") != std::string::npos && program &&
              program->is_string() && program->str() == expected_program && cwd &&
              cwd->is_string() && cwd->str() == expected_cwd &&
              scripted->outgoing.find("--g") != std::string::npos &&
              scripted->outgoing.find("\"A\"") != std::string::npos,
          "仅 cppdbg 配置时活动 .py 按配置启动，默认 cwd 为工作区根");
    dap.stop();
  }
  {
    // 没有任何标签页，但 launch.json 有显式配置：仍按配置启动。
    const fs::path project = root / "debug-config-no-tab";
    const fs::path script = project / "main.py";
    write_file(script, "print('no tab')\n");
    write_file(project / ".vscode" / "launch.json", R"({
      "configurations": [{
        "name":"Python no tab","type":"debugpy",
        "program":"${workspaceFolder}/main.py","args":["--no-tab"]
      }]
    })");
    auto transport = std::make_unique<ScriptedTransport>();
    ScriptedTransport* scripted = transport.get();
    core::DapClient dap;
    dap.attach(std::move(transport));
    ui::Workspace workspace(ui::Theme{});
    workspace.set_metrics(8, 16, 20, 15);
    workspace.resize(1280, 860);
    workspace.set_dap_client(&dap);
    workspace.open_folder(project.string());
    ui::KeyEvent start;
    start.key = ui::Key::F5;
    workspace.key(start);
    scripted->incoming += dap_frame(dap_response(1, "initialize", "{}"));
    dap.pump();
    const auto requests = dap_requests(scripted->outgoing);
    const ScriptedDapRequest* launch = last_dap_request(requests, "launch");
    const core::Json* program = launch ? launch->arguments.find("program") : nullptr;
    const std::string expected_program =
        core::from_path(fs::absolute(script).lexically_normal());
    check(dap.running() && workspace.debugging() && program && program->is_string() &&
              program->str() == expected_program &&
              scripted->outgoing.find("--no-tab") != std::string::npos,
          "无标签页但存在显式 launch.json 配置时按配置启动");
    dap.stop();
  }
  {
    const fs::path project = root / "debug-no-tab-no-config";
    write_file(project / "readme.txt", "x\n");
    core::DapClient dap;
    dap.attach(std::make_unique<ScriptedTransport>());
    ui::Workspace workspace(ui::Theme{});
    workspace.set_metrics(8, 16, 20, 15);
    workspace.resize(1280, 860);
    workspace.set_dap_client(&dap);
    workspace.open_folder(project.string());
    ui::KeyEvent start;
    start.key = ui::Key::F5;
    workspace.key(start);
    PositionPainter panel_view;
    workspace.draw(panel_view);
    check(!dap.running() && painter_has_text(panel_view, "没有可调试的文件"),
          "既无配置也无标签页时给出明确提示");
    dap.stop();
  }
}

void test_cairo_ui_font_split() {
  cairo_surface_t* surface = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, 320, 120);
  cairo_t* cr = cairo_create(surface);
  {
    ui::CairoPainter p(cr, 320, 120, 18);
    check(!p.ui_font(), "CairoPainter 默认使用编辑器等宽字体");
    const double mono_i = p.text_width("iii");
    const double mono_w = p.text_width("WWW");
    check(std::abs(mono_i - mono_w) < 0.01, "等宽模式下 iii 与 WWW 宽度相等");
    {
      ui::UiFontScope ui_scope(p);
      check(p.ui_font(), "UiFontScope 内切换为 UI 字体模式");
      const double ui_i = p.text_width("iii");
      const double ui_w = p.text_width("WWW");
      check(ui_i + 4.0 < ui_w, "UI 比例字体（Allo）下 iii 明显窄于 WWW");
      p.text(8, 32, "Quanta Settings 123", ui::Color::hex(0x222222));
      p.text(8, 60, "设置 · 自动保存", ui::Color::hex(0x222222));
    }
    check(!p.ui_font() && std::abs(p.text_width("iii") - p.text_width("WWW")) < 0.01,
          "离开 UiFontScope 后恢复编辑器等宽字体");
  }
  cairo_destroy(cr);
  cairo_surface_destroy(surface);
}

void test_terminal_workspace_integration(const fs::path& root) {
  const fs::path proj = root / "term-ws";
  const fs::path sub = proj / "sub";
  fs::create_directories(sub);
  const fs::path src = proj / "hello.cpp";
  write_file(src, "line1\nline2\nline3\nline4\nline5_target\n");

  ui::Workspace ws(ui::resolve_theme("Quanta Dark"));
  MemoryClipboard clipboard;
  ws.set_clipboard(&clipboard);
  ws.set_metrics(9, 18, 20, 15);
  ws.resize(1280, 860);
  ws.open_folder(proj.string());

  ui::KeyEvent toggle{};
  toggle.ctrl = true;
  toggle.code = '`';
  ws.key(toggle);

  // 1) 动态 PTY 尺寸变更（resize 后 take_resize 返回最新 cols/rows）
  int cols = 0, rows = 0;
  check(ws.term_take_resize(0, cols, rows) && cols > 80 && rows >= 5,
        "Workspace 打开终端后计算正确网格尺寸并上报 take_resize");
  ws.resize(900, 620);
  check(ws.term_take_resize(0, cols, rows) && cols < 100,
        "Workspace 窗口缩放后重新上报最新 PTY 网格尺寸");
  ws.resize(1280, 860);
  ws.term_take_resize(0, cols, rows);

  // 2) Escape 透传给终端（不窃取焦点），Bracketed Paste 粘贴
  ws.term_feed(0, "\x1b[?2004h");
  ui::KeyEvent esc{};
  esc.key = ui::Key::Escape;
  ws.key(esc);
  std::string out_bytes;
  check(ws.term_take_input(0, out_bytes) && out_bytes == "\x1b",
        "Workspace 终端聚焦时 Escape 透传给 TUI 不丢焦点");

  clipboard.value = "a\nb";
  ui::KeyEvent paste{};
  paste.ctrl = true;
  paste.shift = true;
  paste.code = 'v';
  ws.key(paste);
  check(ws.term_take_input(0, out_bytes) && out_bytes == "\x1b[200~a\nb\x1b[201~",
        "Workspace Ctrl+Shift+V 按 ?2004h 自动包上 Bracketed Paste");

  // 3) OSC 52 剪贴板写入、OSC 0 动态标题、OSC 7 工作目录继承（Windows 为 /D:/... 形式）
  std::string osc7_path = sub.generic_string();
  if (osc7_path.empty() || osc7_path.front() != '/') osc7_path.insert(0, 1, '/');
  ws.term_feed(0, "\x1b]0;ipython-dev\x07\x1b]7;file://host" + osc7_path +
                      "\x07\x1b]52;c;b3NjLTUy\x07");
  check(clipboard.value == "osc-52", "Workspace term_feed 处理 OSC 52 写入系统剪贴板");

  ws.term_new_tab();
  std::string new_dir;
  check(ws.term_wants_start(1, new_dir) && fs::path(new_dir) == sub,
        "Workspace 新开终端标签继承活动终端 OSC 7 工作目录");
  ws.term_close_tab(1);

  // 4) IME 光标定位跟随终端光标 & 滚轮事件在终端内不滚动编辑器
  PositionPainter pos_p;
  ws.draw(pos_p);
  int ix = 0, iy = 0, ih = 0;
  check(ws.ime_caret_rect(ix, iy, ih) && iy > 500 && ih == 20,
        "Workspace 终端聚焦时 ime_caret_rect 跟随终端光标底部");

  ws.term_feed(0, "hello.cpp:5:3 error here\r\n");
  for (int i = 0; i < 40; ++i) {
    ws.term_feed(0, "scroll-row-" + std::to_string(i) + "\r\n");
  }
  ws.scroll_at(600, 760, -5, false);
  ws.scroll_at(600, 760, 5, false);

  // 5) Ctrl+Click 终端里 file:line:col 跳转打开源码
  ws.term_feed(0, "\x1b[2J\x1b[Hhello.cpp:5:3 error here\r\n");
  ws.draw(pos_p);
  const auto it = std::find_if(pos_p.entries.begin(), pos_p.entries.end(), [](const auto& e) {
    return e.text.find("hello.cpp:5:3") != std::string::npos;
  });
  check(it != pos_p.entries.end(), "终端绘制包含可点击的 file:line:col 错误行");
  if (it != pos_p.entries.end()) {
    ws.mouse_down(it->x + 5, it->baseline - 4, false, false, true);
    check(ws.title().find("hello.cpp") != std::string::npos,
          "Ctrl+点击终端里的 file:line:col 打开对应源码文件");
  }

  // 6) 真实 Cairo 离屏渲染 TUI + Nerd Font + Truecolor + 中文 + 粗斜体 验证图
  {
    cairo_surface_t* surf = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, 1280, 420);
    cairo_t* cr = cairo_create(surf);
    ui::CairoPainter painter(cr, 1280, 420, 15);
    ui::Terminal tui;
    tui.set_visible(true);
    tui.set_focused(true);
    tui.set_show_header(false);
    tui.set_metrics(painter.advance(), painter.advance_wide(), painter.line_height(),
                    painter.ascent());
    tui.resize({0, 0, 1280, 420});
    tui.feed("\x1b[1;38;2;122;162;247m╭─ CPU 42% ─ Mem 6.2/32 GiB ─ btop/Quanta ──────────────────────╮\x1b[0m\r\n");
    tui.feed("\x1b[38;2;158;206;106m\uf07c ~/envs/Quanta\x1b[0m \x1b[38;2;187;154;247m\ue0b0\x1b[0m "
             "\x1b[3mgit:main\x1b[0m \x1b[1;38;2;247;118;142m中文对齐测试\x1b[0m  "
             "\x1b[38;2;125;207;255m⣀⣤⣶⣿⣶⣤⣀\x1b[0m  info \x1b[1m↵\x1b[0m\r\n");
    tui.feed("\x1b[48;2;46;52;64m\x1b[38;2;236;239;244m 24-bit Truecolor + Bold + Italic + Nerd Icons + Braille ⣿ \x1b[0m\r\n");
    tui.draw(painter, ui::resolve_theme("Quanta Dark"));
    const bool saved = cairo_surface_write_to_png(surf, "build/agent/terminal-tui-verify.png") ==
                       CAIRO_STATUS_SUCCESS;
    check(saved, "渲染 libghostty-vt 真彩与 Nerd Font 验证图");
    cairo_destroy(cr);
    cairo_surface_destroy(surf);
  }

  // 7) 分屏不互换、关闭/隐藏保留配对、活动栏一键终端、切目录后新终端 CWD 同步
  {
    const fs::path proj2 = root / "term-ws-2";
    fs::create_directories(proj2);
    ui::Workspace w2(ui::resolve_theme("Quanta Dark"));
    w2.set_metrics(9, 18, 20, 15);
    w2.resize(1280, 860);
    w2.open_folder(proj.string());
    // 活动栏终端图标（work_bottom() - 94）一键开关终端
    w2.mouse_down(24, 860 - 26 - 94 + 20, false);
    w2.term_feed(0, "LEFT_PANE\r\n");
    w2.term_new_tab();
    w2.term_feed(1, "RIGHT_PANE\r\n");
    PositionPainter p2;
    auto click_row = [&](const std::string& label) {
      p2.entries.clear();
      w2.draw(p2);
      for (const auto& e : p2.entries) {
        if (e.text == label && e.x > 900) {
          w2.mouse_down(e.x + 2, e.baseline - 4, false);
          return true;
        }
      }
      return false;
    };
    check(click_row("终端"), "右侧终端列表点击切回第一终端");
    w2.toggle_term_split();  // left=0, right=1
    p2.entries.clear();
    w2.draw(p2);
    auto x_of = [&](std::string_view needle) {
      for (const auto& e : p2.entries)
        if (e.text.find(needle) != std::string::npos) return e.x;
      return -1.0;
    };
    const double lx0 = x_of("LEFT_PANE");
    const double rx0 = x_of("RIGHT_PANE");
    check(lx0 > 0 && rx0 > lx0, "分屏初始状态左窗格在左、右窗格在右");

    check(click_row("终端 2"), "分屏下点击右侧终端列表第二项");  // 只切焦点，绝不左右对调
    p2.entries.clear();
    w2.draw(p2);
    check(x_of("LEFT_PANE") == lx0 && x_of("RIGHT_PANE") == rx0,
          "分屏下点击右侧终端标签只切换焦点，不左右互换");

    // 隐藏底部面板再通过活动栏唤起，分屏关系保持不散
    w2.hide_bottom();
    w2.mouse_down(24, 860 - 26 - 94 + 20, false);
    p2.entries.clear();
    w2.draw(p2);
    check(x_of("LEFT_PANE") == lx0 && x_of("RIGHT_PANE") == rx0,
          "隐藏底部面板后重新唤起终端保留原分屏配对");

    // 切到新工作区 proj2 后新建终端不得沿用旧工作区 proj 的 cwd
    w2.term_feed(1, "\x1b]7;file://host" + proj.string() + "\x07");
    w2.open_folder(proj2.string());
    w2.term_new_tab();
    std::string dir2;
    check(w2.term_wants_start(w2.term_tab_count() - 1, dir2) && fs::path(dir2) == proj2,
          "打开新文件夹后新建终端使用新工作区根目录而非旧目录");
  }

  // 8) 编辑菜单高度与尾页滚动校验（Alt+↑ 不留豆腐块、尾页不留大段空白）
  {
    ui::Workspace wm(ui::resolve_theme("Quanta Light"));
    wm.set_metrics(9, 18, 20, 15);
    wm.resize(1280, 620);
    PositionPainter pm;
    wm.draw(pm);
    double menu_x = 100;
    for (const auto& e : pm.entries) {
      if (e.text == "编辑" && e.baseline < 35) {
        menu_x = e.x + 10;
        wm.mouse_down(e.x + 2, e.baseline - 5, false);
        break;
      }
    }
    pm.entries.clear();
    wm.draw(pm);
    for (int k = 0; k < 20; ++k) wm.scroll_at(menu_x, 100, 3, false);
    pm.entries.clear();
    wm.draw(pm);
    double max_y = 0;
    bool has_last = false;
    for (const auto& e : pm.entries) {
      if (e.text == "转置字符") has_last = true;
      if (e.baseline > max_y && e.baseline < 620) max_y = e.baseline;
    }
    check(has_last && max_y > 500, "矮窗口下菜单滚到底部仍占满菜单区且能看到末项");
  }
}

void test_sidebar_hover_isolation_and_bottom_status_bar(const fs::path& root) {
  const fs::path file = root / "status-bar-pin.cpp";
  write_file(file, "int main() {\n  return 0;\n}\n");

  ui::Workspace ws(ui::resolve_theme("Quanta Dark"));
  ws.set_metrics(9, 18, 20, 15);
  ws.resize(1280, 860);
  ws.open_path(file.string());

  // 1) 状态栏始终钉死在窗口最底部（在终端/输出面板之下），且底部点击依然有效
  PositionPainter pm;
  ws.draw(pm);  // 先渲染一帧以填充活动栏热区
  pm.entries.clear();
  ws.mouse_down(24, 860 - 26 - 94 + 20, false);  // 打开终端面板
  ws.draw(pm);
  double ln_y = -1;
  double ln_x = -1;
  double term_tab_y = -1;
  for (const auto& e : pm.entries) {
    if (e.text.find("Ln 1, Col 1") != std::string::npos) {
      ln_x = e.x;
      ln_y = e.baseline;
    }
    if (e.text == "终端" && e.baseline > 100 && e.baseline < 834) {
      term_tab_y = e.baseline;
    }
  }
  check(term_tab_y > 0 && ln_y > 834.0 && term_tab_y < ln_y,
        "打开终端面板后状态栏仍固定在窗口最底边且位于终端标签行之下");
  ws.mouse_down(ln_x + 4, 845, false);
  pm.entries.clear();
  ws.draw(pm);
  const bool goto_open = std::any_of(pm.entries.begin(), pm.entries.end(), [](const auto& e) {
    return e.text.find("跳转到行") != std::string::npos;
  });
  check(goto_open, "点击固定底栏 Ln/Col 仍打开转到行");
  ui::KeyEvent esc;
  esc.key = ui::Key::Escape;
  ws.key(esc);

  // 2) 在编辑器区域移动鼠标，不会横向串行高亮 Scm(Git) / DebugPanel / Outline 的行
  const ui::Theme dark = ui::resolve_theme("Quanta Dark");
  auto render_view = [](auto&& draw_fn) {
    cairo_surface_t* surf = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, 320, 400);
    cairo_t* cr = cairo_create(surf);
    ui::CairoPainter painter(cr, 320, 400, 15);
    draw_fn(painter);
    cairo_surface_flush(surf);
    const unsigned char* data = cairo_image_surface_get_data(surf);
    const int stride = cairo_image_surface_get_stride(surf);
    std::vector<unsigned char> buf(static_cast<size_t>(stride) * 400);
    std::memcpy(buf.data(), data, buf.size());
    cairo_destroy(cr);
    cairo_surface_destroy(surf);
    return buf;
  };

  // Scm(Git)
  ui::Scm scm;
  scm.set_metrics(9, 18, 20, 15);
  scm.resize({48, 30, 240, 340});
  scm.set_visible(true);
  scm.set_status("## main\n M modified.cpp\n?? untracked.cpp\n");
  scm.mouse_move(10, 10);
  const auto scm_idle = render_view([&](ui::Painter& p) { scm.draw(p, dark); });
  scm.mouse_move(500, 95);  // 横坐标在编辑器内、纵坐标正对第一条改动行
  const auto scm_editor_hover = render_view([&](ui::Painter& p) { scm.draw(p, dark); });
  scm.mouse_move(120, 95);  // 真的悬停在侧栏内部行上
  const auto scm_inside_hover = render_view([&](ui::Painter& p) { scm.draw(p, dark); });
  check(scm_idle == scm_editor_hover && scm_inside_hover != scm_idle,
        "Git 侧栏在编辑器区悬停不高亮，侧栏内悬停正常高亮");

  // DebugPanel(运行和调试)
  ui::DebugPanel dbg;
  dbg.set_metrics(9, 18, 20, 15);
  dbg.resize({48, 30, 240, 340});
  dbg.set_visible(true);
  dbg.set_breakpoints({{file.string(), "status-bar-pin.cpp", 2, "", ""}});
  dbg.mouse_move(10, 10);
  const auto dbg_idle = render_view([&](ui::Painter& p) { dbg.draw(p, dark); });
  dbg.mouse_move(500, 120);
  const auto dbg_editor_hover = render_view([&](ui::Painter& p) { dbg.draw(p, dark); });
  dbg.mouse_move(120, 120);
  const auto dbg_inside_hover = render_view([&](ui::Painter& p) { dbg.draw(p, dark); });
  check(dbg_idle == dbg_editor_hover && dbg_inside_hover != dbg_idle,
        "运行和调试侧栏在编辑器区悬停不高亮，侧栏内悬停正常高亮");

  // Outline(大纲)
  ui::Outline outline;
  outline.set_metrics(9, 18, 20, 15);
  outline.resize({48, 30, 240, 340});
  outline.set_visible(true);
  outline.set_entries({{"main", 0, 0}, {"helper", 10, 0}});
  outline.mouse_move(10, 10);
  const auto out_idle = render_view([&](ui::Painter& p) { outline.draw(p, dark); });
  outline.mouse_move(500, 95);
  const auto out_editor_hover = render_view([&](ui::Painter& p) { outline.draw(p, dark); });
  outline.mouse_move(120, 95);
  const auto out_inside_hover = render_view([&](ui::Painter& p) { outline.draw(p, dark); });
  check(out_idle == out_editor_hover && out_inside_hover != out_idle,
        "大纲侧栏在编辑器区悬停不高亮，侧栏内悬停正常高亮");

  // 3) 点击文件树或打开设置页后，再点击终端输入 q / Ctrl+C 必须直达终端而非被文件树或设置吞掉
  ws.mouse_down(120, 110, false);  // 点击侧栏文件树（sidebar_focus_ = true）
  ws.mouse_down(500, 720, false);  // 再点回终端正文
  std::string term_in;
  ws.term_take_input(0, term_in);
  term_in.clear();
  ui::KeyEvent qev;
  qev.code = 'q';
  ws.key(qev);
  if (!qev.ctrl && !qev.alt && !ws.take_key_eaten()) ws.text("q");
  ui::KeyEvent cev;
  cev.ctrl = true;
  cev.code = 'c';
  ws.key(cev);
  ws.term_take_input(0, term_in);
  check(term_in == "q\x03", "从侧栏切回终端后 q 与 Ctrl+C 仍正常送达 PTY");

  ws.mouse_down(24, 860 - 26 - 48 + 20, false);  // 打开设置页
  ws.draw(pm);
  ws.mouse_down(500, 720, false);                // 在设置页打开时点回终端
  term_in.clear();
  ws.key(qev);
  if (!qev.ctrl && !qev.alt && !ws.take_key_eaten()) ws.text("q");
  ws.key(cev);
  ws.term_take_input(0, term_in);
  check(term_in == "q\x03", "设置页打开时点击终端后 q 与 Ctrl+C 仍正常送达 PTY");

  // 4) 浅色主题下终端自动提升亮色 24-bit RGB 前景对比度，且盲文点阵保留清晰行列间隙
  {
    ui::Terminal light_term;
    const ui::Theme light = ui::resolve_theme("Solarized Light");
    cairo_surface_t* surf = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, 420, 120);
    cairo_t* cr = cairo_create(surf);
    ui::CairoPainter cp(cr, 420, 120, 15);
    light_term.set_metrics(cp.advance(), cp.advance_wide(), cp.line_height(), cp.ascent());
    light_term.resize({0, 0, 420, 120});
    light_term.set_visible(true);
    light_term.feed("\x1b[38;2;240;240;245mREADABLE_LIGHT  \xe2\xa3\xbf\xe2\xa3\xbf\xe2\xa3\xbf\x1b[0m\r\n");
    light_term.draw(cp, light);
    cairo_surface_flush(surf);
    const unsigned char* data = cairo_image_surface_get_data(surf);
    const int stride = cairo_image_surface_get_stride(surf);
    int dark_text_pixels = 0;
    for (int y = 36; y < 80; ++y) {
      const uint32_t* row = reinterpret_cast<const uint32_t*>(data + y * stride);
      for (int x = 10; x < 240; ++x) {
        const uint32_t px = row[x];
        const int r = (px >> 16) & 0xFF;
        const int g = (px >> 8) & 0xFF;
        const int b = px & 0xFF;
        if (r + g + b < 450) ++dark_text_pixels;
      }
    }
    cairo_surface_write_to_png(surf, "build/agent/btop-light-verify.png");
    cairo_destroy(cr);
    cairo_surface_destroy(surf);
    check(dark_text_pixels > 40, "浅色主题下过亮 24-bit 前景色自动压暗保证清晰可读");
  }

  // 5) 长文件名在宽裕标签栏下不再被 240px 强行截断，且启用原生菜单栏后自动隐藏自绘菜单条
  {
    ui::Workspace ws_tab(ui::Theme{});
    ws_tab.set_metrics(8, 16, 20, 15);
    ws_tab.resize(1280, 860);
    const fs::path long_file = root / "AuctionDemandCommitment.h";
    write_file(long_file, "#pragma once\n");
    ws_tab.open_path(long_file.string());
    PositionPainter pp;
    ws_tab.draw(pp);
    double name_x = -1, plus_x = -1;
    for (const auto& e : pp.entries) {
      if (e.text == "AuctionDemandCommitment.h" && e.baseline < 64) name_x = e.x;
      if (e.text == "+" && e.baseline < 64) plus_x = e.x;
    }
    check(name_x > 0 && plus_x > name_x + pp.text_width("AuctionDemandCommitment.h") + 28,
          "长文件名标签在空间充裕时完整展示不被截断");

    ws_tab.set_native_menu(true);
    PositionPainter pp_native;
    ws_tab.draw(pp_native);
    bool has_drawn_menu = false;
    double tab_baseline = 999;
    for (const auto& e : pp_native.entries) {
      if (e.text == "文件" && e.baseline < 32) has_drawn_menu = true;
      if (e.text == "AuctionDemandCommitment.h" && e.baseline < tab_baseline)
        tab_baseline = e.baseline;
    }
    ui::KeyEvent cp;
    cp.ctrl = true;
    cp.shift = true;
    cp.code = 'p';
    ws_tab.key(cp);
    ws_tab.text("保存");
    PositionPainter pp_cmd;
    ws_tab.draw(pp_cmd);
    const bool has_cmd = std::any_of(pp_cmd.entries.begin(), pp_cmd.entries.end(),
                                     [](const auto& e) { return e.text == "文件：保存"; });
    check(!has_drawn_menu && tab_baseline < 30 && has_cmd,
          "原生菜单模式下隐藏自绘菜单栏且命令面板仍保留全部命令");
  }

  // 6) 浅色主题下终端在浮点行高/纵坐标下也不会在黑底区域之间漏出白底横线；设置页同卡移动不触发重绘
  {
    ui::Terminal seam_term;
    const ui::Theme light = ui::resolve_theme("Quanta Light");
    cairo_surface_t* surf = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, 320, 220);
    cairo_t* cr = cairo_create(surf);
    ui::CairoPainter cp(cr, 320, 220, 15);
    seam_term.set_metrics(cp.advance(), cp.advance_wide(), 21.3, 16.0);
    seam_term.resize({0, 10.35, 320, 200});
    seam_term.set_visible(true);
    seam_term.set_show_header(false);
    seam_term.feed("\x1b[48;2;0;0;0m"
                   "                              \r\n"
                   "                              \r\n"
                   "                              \r\n"
                   "                              \r\n"
                   "                              \x1b[0m");
    seam_term.draw(cp, light);
    cairo_surface_flush(surf);
    const unsigned char* data = cairo_image_surface_get_data(surf);
    const int stride = cairo_image_surface_get_stride(surf);
    int leaked = 0;
    for (int y = 24; y < 105; ++y) {
      const uint32_t* row = reinterpret_cast<const uint32_t*>(data + y * stride);
      for (int x = 20; x < 200; ++x) {
        const uint32_t px = row[x];
        if ((px & 0xFFFFFFu) != 0) ++leaked;
      }
    }
    cairo_destroy(cr);
    cairo_surface_destroy(surf);
    check(leaked == 0, "浮点行高下终端纯黑背景相邻行无 1px 白底横线渗漏");

    ui::Workspace ws_set(ui::resolve_theme("Quanta Light"));
    ws_set.set_metrics(8, 16, 20, 15);
    ws_set.resize(1280, 860);
    ws_set.open_path((root / "AuctionDemandCommitment.h").string());
    ws_set.show_settings();
    PositionPainter pp_set;
    ws_set.draw(pp_set);
    ws_set.mouse_move(640, 185);
    const bool moved_first = ws_set.take_move_redraw();
    ws_set.mouse_move(642, 186);
    const bool moved_same = ws_set.take_move_redraw();
    check(moved_first && !moved_same, "设置页同一卡片内微移鼠标不触发冗余全窗重绘");
  }

  // 7) 拖动终端上边界调整高度时（不经过 take_move_redraw 的 mouseDragged 路径）也必须触发全窗重绘，
  //    不能只做终端增量重绘而把旧「终端 输出 问题 端口」标题栏与提示符残影留在背景上。
  {
    const ui::Theme light = ui::resolve_theme("Quanta Light");
    ui::Workspace ws_drag(light);
    cairo_surface_t* surf = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, 1280, 860);
    cairo_t* cr = cairo_create(surf);
    ui::CairoPainter cp(cr, 1280, 860, 15);
    ws_drag.set_metrics(cp.advance(), cp.advance_wide(), cp.line_height(), cp.ascent());
    ws_drag.resize(1280, 860);
    fs::create_directories(root / "drag-ws");
    ws_drag.open_folder((root / "drag-ws").string());
    ws_drag.new_blank();
    ws_drag.toggle_terminal();
    ui::Rect dmg;
    ws_drag.draw_retained(cp, dmg);
    ws_drag.term_feed(0, "~/softwares/Quanta> btop\r\n");
    ws_drag.draw_retained(cp, dmg);
    check(!ws_drag.needs_full_repaint(), "终端增量绘制前进入稳态增量模式");

    // 抓取终端面板上边界（860 - 26 状态栏 - 220 默认面板高 = 614）向上连拖四步。
    const double start_y = 860.0 - 26.0 - 220.0;
    ws_drag.mouse_down(500, start_y, false);
    bool all_full_up = true;
    for (int step = 1; step <= 4; ++step) {
      ws_drag.mouse_move(500, start_y - step * 40.0);
      dmg = ui::Rect{};
      ws_drag.draw_retained(cp, dmg);
      if (dmg.w < 1279.0 || dmg.h < 859.0) all_full_up = false;
    }
    ws_drag.mouse_up(500, start_y - 160.0);
    ws_drag.draw_retained(cp, dmg);
    check(all_full_up, "向上拖动终端分割线每帧都触发完整重绘不留残影");

    // 再拖回下方，确认刚露出的工作区区域（原终端标题栏与首行位置 y=462..510）被干净擦除。
    ws_drag.mouse_down(500, start_y - 160.0, false);
    ws_drag.mouse_move(500, start_y);
    dmg = ui::Rect{};
    ws_drag.draw_retained(cp, dmg);
    ws_drag.mouse_up(500, start_y);
    cairo_surface_flush(surf);
    const unsigned char* data = cairo_image_surface_get_data(surf);
    const int stride = cairo_image_surface_get_stride(surf);
    const uint32_t bg_px = reinterpret_cast<const uint32_t*>(data + 465 * stride)[400];
    int ghost_px = 0;
    for (int y = 460; y <= 505; ++y) {
      const uint32_t* row = reinterpret_cast<const uint32_t*>(data + y * stride);
      for (int x = 400; x <= 900; ++x) {
        if (row[x] != bg_px) ++ghost_px;
      }
    }
    cairo_destroy(cr);
    cairo_surface_destroy(surf);
    check(dmg.w >= 1279.0 && dmg.h >= 859.0 && ghost_px == 0,
          "向下缩回终端后原面板位置无标题栏或提示符残影");
  }

  // 8) VNC / 远程 X11 默认关闭平滑滚动时：一次滚轮直接到位（animating() == false），
  //    且 draw_retained() 仅上报编辑区单个紧凑矩形，绝不触发 6 段 35ms 动画瀑布。
  {
    const fs::path big = root / "vnc_scroll.cpp";
    std::string lines;
    for (int i = 0; i < 200; ++i) lines += "int line_" + std::to_string(i) + " = " + std::to_string(i) + ";\n";
    write_file(big, lines);
    ui::Workspace ws_vnc(ui::resolve_theme("Quanta Light"));
    cairo_surface_t* surf = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, 1280, 860);
    cairo_t* cr = cairo_create(surf);
    ui::CairoPainter cp(cr, 1280, 860, 15);
    ws_vnc.set_metrics(cp.advance(), cp.advance_wide(), cp.line_height(), cp.ascent());
    ws_vnc.resize(1280, 860);
    ws_vnc.set_smooth_scroll_default(false);
    ws_vnc.open_path(big.string());
    ui::Rect dmg;
    ws_vnc.draw_retained(cp, dmg);
    ws_vnc.scroll_at(600, 300, 3, false);
    const bool anim_off = !ws_vnc.animating();
    dmg = ui::Rect{};
    ws_vnc.draw_retained(cp, dmg);
    cairo_destroy(cr);
    cairo_surface_destroy(surf);
    check(anim_off && dmg.x >= 280.0 && dmg.y >= 80.0 && dmg.w > 800.0 && dmg.w < 1200.0 &&
              dmg.h > 600.0 && dmg.h < 800.0,
          "关闭平滑滚动后单次滚轮单帧到位且仅上报单个编辑区脏矩形");
  }

#ifndef _WIN32
  // 9) POSIX Shell 后台 I/O 线程完整排空突发输出并保留子进程退出前的末尾字节。
  {
    const char* old_shell = std::getenv("SHELL");
    const std::string saved_shell = old_shell ? old_shell : "";
    set_env("SHELL", "/bin/sh");
    platform::Shell sh;
    check(sh.start(root.string(), 120, 40), "Shell 后台读线程启动成功");
    if (old_shell)
      set_env("SHELL", saved_shell.c_str());
    else
      ::unsetenv("SHELL");
    sh.write("awk 'BEGIN{for(i=0;i<1500;i++)print \"BURST_\"i\"_0123456789ABCDEF\"}'; exit\n");
    std::string collected;
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    while (std::chrono::steady_clock::now() < deadline) {
      const int pfd = sh.fd();
      if (pfd >= 0) {
        pollfd pf{pfd, POLLIN, 0};
        ::poll(&pf, 1, 20);
      } else {
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
      }
      const std::string chunk = sh.read();
      if (!chunk.empty()) collected.append(chunk);
      if (!sh.running() && !sh.has_output()) break;
    }
    sh.stop();
    check(collected.find("BURST_0_0123456789ABCDEF") != std::string::npos &&
              collected.find("BURST_1499_0123456789ABCDEF") != std::string::npos,
          "Shell 后台 I/O 线程无丢失排空 1500 行突发输出至退出末尾");
  }
#endif
}

void test_workspace_precise_trackpad_scroll(const fs::path& root) {
  const fs::path p = root / "trackpad_scroll.txt";
  std::string content;
  for (int i = 0; i < 200; ++i) content += "row " + std::to_string(i) + "\n";
  write_file(p, content);

  ui::Workspace ws(ui::Theme{});
  ws.set_metrics(9.0, 18.0, 20.0, 15.0);
  ws.resize(1000, 700);
  ws.open_path(p.string());
  ws.set_smooth_scroll_default(true);

  for (int i = 0; i < 5; ++i) ws.scroll_at(500, 350, 0.25, false);
  check(!ws.animating() && std::abs(ws.active_scroll_pos() - 1.25) < 1e-6 &&
            ws.active_scroll_row() == 1,
        "Workspace 触控板亚行惯性滚动直接连续推进而不卡顿或重启动画");

  ws.scroll_at(500, 350, -0.35, false);
  check(!ws.animating() && std::abs(ws.active_scroll_pos() - 0.90) < 1e-6 &&
            ws.active_scroll_row() == 0,
        "Workspace 触控板反向回滚可连续跨行回到 0.90");

  // 触控板单帧位移恰好撞上行高整数倍（如 macOS dy=20pt/lh=20 -> rows=1.0）时，
  // 绝不能被误判为鼠标离散滚轮启动弹簧并在下一帧被吞掉 90% 位移。
  ws.scroll_at(500, 350, 0.95, false, false, true);
  ws.scroll_at(500, 350, 1.0, false, false, true);
  ws.scroll_at(500, 350, 1.05, false, false, true);
  check(!ws.animating() && std::abs(ws.active_scroll_pos() - 3.90) < 1e-6,
        "Workspace 触控板整数倍行高位移不误触弹簧、零位移吞噬");

  // 同样验证 ScrollModel 视图（如 DiffView）：precise=true 下整数行增量也不启动弹簧。
  const fs::path p2 = root / "trackpad_scroll_b.txt";
  std::string content2 = content;
  content2 += "extra tail\n";
  write_file(p2, content2);
  ws.compare_files(p.string(), p2.string());
  PositionPainter dp;
  ws.draw(dp);
  const double diff_start = ws.active_scroll_pos();
  ws.scroll_at(500, 350, -1.0, false, false, true);
  ws.scroll_at(500, 350, -2.0, false, false, true);
  check(!ws.animating() && std::abs(ws.active_scroll_pos() - std::max(0.0, diff_start - 3.0)) < 1e-6,
        "DiffView ScrollModel 触控板整数倍行高位移不误触弹簧");
}

void test_terminal_trackpad_horizontal_drift_ignored() {
  ui::Workspace ws(ui::Theme{});
  ws.set_metrics(9.0, 18.0, 20.0, 15.0);
  ws.resize(1000, 800);
  ws.toggle_terminal();
  PositionPainter p;
  ws.draw(p);
  for (int i = 0; i < 80; ++i) ws.term_feed(0, "trow-" + std::to_string(i) + "\r\n");

  const auto has_text = [&](const std::string& needle) {
    p.entries.clear();
    ws.draw(p);
    for (const auto& e : p.entries) {
      if (e.text.find(needle) != std::string::npos) return true;
    }
    return false;
  };

  check(has_text("trow-79"), "终端喂入 80 行后底端行 trow-79 可见");

  ws.reset_scroll_accum();
  for (int i = 0; i < 30; ++i) ws.scroll_at(500, 700, -0.5, false, false);
  check(!has_text("trow-79") && has_text("trow-65"),
        "终端触控板向上累计小数滚动 15 行后定位到历史输出");

  for (int i = 0; i < 60; ++i) ws.scroll_at(500, 700, 0.02, true, false);
  check(!has_text("trow-79") && has_text("trow-65"),
        "终端触控板横向微漂移（dx）不会触发垂直回滚");

  ws.reset_scroll_accum();
  ws.scroll_at(500, 700, 15.0, true, true);
  check(has_text("trow-79"), "终端按住 Shift 垂直滚轮仍可向下滚回底端");
}

void test_terminal_macos_cmd_and_arrow_keys() {
  ui::Workspace ws(ui::Theme{});
  MemoryClipboard clip;
  ws.set_clipboard(&clip);
  ws.set_metrics(9.0, 18.0, 20.0, 15.0);
  ws.resize(1000, 800);
  ws.toggle_terminal();
  PositionPainter p;
  ws.draw(p);
  ws.term_feed(0, "echo hello_world\r\n");
  p.entries.clear();
  ws.draw(p);

  // 1) 上/下方向键在终端内标记为已消费，避免平台层把 macOS PUA 字符塞入命令行
  ui::KeyEvent up{};
  up.key = ui::Key::Up;
  ws.key(up);
  std::string out;
  check(ws.take_key_eaten() && ws.term_take_input(0, out) && out == "\x1b[A",
        "终端上方向键标记 key_eaten 且只输出标准 VT 序列");

  ui::KeyEvent plain_a{};
  plain_a.code = 'a';
  ws.key(plain_a);
  out.clear();
  check(!ws.take_key_eaten() && !ws.term_take_input(0, out),
        "终端普通可打印键不提前吞掉，继续留给输入法/text()路径");

  // 2) Command + Delete (Backspace) 发送 Ctrl+U (0x15) 删除整行
  ui::KeyEvent cmd_del{};
  cmd_del.key = ui::Key::Backspace;
  cmd_del.super = true;
  ws.key(cmd_del);
  out.clear();
  check(ws.take_key_eaten() && ws.term_take_input(0, out) && out == "\x15",
        "macOS 终端 Command+Delete 发送 0x15 清除整行");

  // 3) 选中终端文字后 Command+C 复制选区，绝不误发 Ctrl+C (0x03)
  auto it = std::find_if(p.entries.begin(), p.entries.end(), [](const auto& e) {
    return e.text.find("hello_world") != std::string::npos;
  });
  check(it != p.entries.end(), "找到终端里的 hello_world 行用于拖选复制");
  if (it != p.entries.end()) {
    const double sx = it->x + 5 * 9.0;
    const double sy = it->baseline - 4.0;
    ws.mouse_down(sx, sy, false, false, false);
    ws.mouse_move(sx + 11 * 9.0, sy);
    ws.mouse_up(sx + 11 * 9.0, sy);
  }
  ui::KeyEvent cmd_c{};
  cmd_c.code = 'c';
  cmd_c.super = true;
  ws.key(cmd_c);
  out.clear();
  check(ws.take_key_eaten() && clip.value == "hello_world" && !ws.term_take_input(0, out),
        "macOS 终端选区下 Command+C 写入剪贴板且绝不发送 Ctrl+C");

  // 4) 无选区下 Command+C 同样不发 SIGINT；物理 Ctrl+C 仍正常发 0x03
  ws.key(cmd_c);
  out.clear();
  check(ws.take_key_eaten() && !ws.term_take_input(0, out),
        "macOS 终端无选区下 Command+C 也不发送 SIGINT");

  ui::KeyEvent ctrl_c{};
  ctrl_c.code = 'c';
  ctrl_c.ctrl = true;
  ws.key(ctrl_c);
  out.clear();
  check(ws.take_key_eaten() && ws.term_take_input(0, out) && out == "\x03",
        "终端物理 Ctrl+C 仍正常发送 0x03");

  // 5) Command+V 粘贴剪贴板内容到终端
  clip.value = "ls -la";
  ui::KeyEvent cmd_v{};
  cmd_v.code = 'v';
  cmd_v.super = true;
  ws.key(cmd_v);
  out.clear();
  check(ws.take_key_eaten() && ws.term_take_input(0, out) && out == "ls -la",
        "macOS 终端 Command+V 粘贴剪贴板内容");
}

void test_image_tab_preview_layout(const fs::path& root) {
  const fs::path png = root / "preview.png";
  cairo_surface_t* surf = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, 800, 1200);
  cairo_t* cr = cairo_create(surf);
  cairo_set_source_rgb(cr, 0.2, 0.4, 0.8);
  cairo_paint(cr);
  cairo_destroy(cr);
  cairo_surface_write_to_png(surf, png.string().c_str());
  cairo_surface_destroy(surf);

  class ImageCheckPainter : public PositionPainter {
   public:
    double line_height() const override { return 31.0; }
    double ascent() const override { return 25.0; }
    double advance() const override { return 14.0; }
    void image(ui::Rect dst, const unsigned char*, int sw, int sh) override {
      last_dst = dst;
      last_sw = sw;
      last_sh = sh;
      ++img_count;
    }
    ui::Rect last_dst{};
    int last_sw = 0;
    int last_sh = 0;
    int img_count = 0;
  } painter;

  ui::Workspace ws(ui::resolve_theme("Solarized Light"));
  ws.set_metrics(painter.advance(), 28.0, painter.line_height(), painter.ascent());
  ws.resize(1280, 860);
  ws.open_path(png.string());
  ws.draw(painter);

  bool saw_fake_line_num = false;
  bool saw_top_caption = false;
  bool saw_status_dims = false;
  for (const auto& e : painter.entries) {
    if (e.text == "1" && e.x >= 280.0 && e.x < 360.0 && e.baseline > 110.0) {
      saw_fake_line_num = true;
    }
    if (e.text.find("preview.png") != std::string::npos &&
        e.text.find("800") != std::string::npos) {
      saw_top_caption = true;
    }
    if (e.text.find("800") != std::string::npos && e.text.find("1200") != std::string::npos &&
        e.baseline > 820.0) {
      saw_status_dims = true;
    }
  }
  check(!saw_fake_line_num, "图片标签页不再在左侧误绘行号 1 与文本编辑器槽");
  check(!saw_top_caption && saw_status_dims,
        "图片上方不绘冗余文字，尺寸与缩放百分比展示在底部状态栏");
  check(painter.img_count == 1 && painter.last_sw == static_cast<int>(painter.last_dst.w) &&
            painter.last_sh == static_cast<int>(painter.last_dst.h),
        "图片预览按展示像素预缩放缓存 1:1 传给 Painter");

  // Ctrl+= / zoom(1) 放大图片而不改全局字号；zoom(0) 重置回自适应大小。
  const double fit_w = painter.last_dst.w;
  const int px_before = ws.font_px();
  ws.zoom(1);
  painter.entries.clear();
  painter.img_count = 0;
  ws.draw(painter);
  const double zoomed_w = painter.last_dst.w;
  ws.zoom(0);
  painter.entries.clear();
  ws.draw(painter);
  const double reset_w = painter.last_dst.w;
  check(ws.font_px() == px_before && zoomed_w > fit_w + 5.0 && std::abs(reset_w - fit_w) < 1.5,
        "图片标签页 Ctrl+= 放大且 Ctrl+0 重置适应视口，不改编辑器字号");
}

void test_image_browser(const fs::path& root) {
  const fs::path project = root / "image-browser-project";
  const fs::path images = project / "images";
  const fs::path nested = images / "nested";
  fs::create_directories(nested);
  const auto make_png = [](const fs::path& path, int width, int height, double r, double g,
                           double b) {
    cairo_surface_t* surface = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, width, height);
    cairo_t* cr = cairo_create(surface);
    cairo_set_source_rgb(cr, r, g, b);
    cairo_paint(cr);
    cairo_destroy(cr);
    const bool ok =
        cairo_surface_write_to_png(surface, path.string().c_str()) == CAIRO_STATUS_SUCCESS;
    cairo_surface_destroy(surface);
    return ok;
  };
  const fs::path alpha = images / "alpha.png";
  const fs::path beta = nested / "beta.png";
  check(make_png(alpha, 320, 200, 0.8, 0.2, 0.2) &&
            make_png(beta, 240, 360, 0.2, 0.4, 0.8),
        "图片浏览：生成两级目录测试图片");
  write_file(project / "demo.py", "print('image browser')\n");
  write_file(images / "notes.txt", "not an image\n");

  class ImageRecordingPainter : public PositionPainter {
   public:
    void image(ui::Rect dst, const unsigned char*, int sw, int sh) override {
      image_rects.push_back(dst);
      source_sizes.emplace_back(sw, sh);
      ++image_count;
    }
    int image_count = 0;
    std::vector<ui::Rect> image_rects;
    std::vector<std::pair<int, int>> source_sizes;
  };

  ui::Workspace ws(ui::resolve_theme("Quanta Light"));
  ws.set_metrics(8, 16, 20, 15);
  ws.resize(1280, 860);
  ws.open_folder(project.string());
  ws.open_path((project / "demo.py").string());

  PositionPainter before;
  ws.draw(before);
  PositionPainter::Entry tree_entry;
  for (const auto& e : before.entries) {
    if (e.text == "demo.py" && e.x < 300.0 && e.baseline > 90.0) {
      tree_entry = e;
      break;
    }
  }
  check(!tree_entry.text.empty(), "图片浏览：文件树显示可右键的文件");
  if (tree_entry.text.empty()) return;
  ws.right_click(tree_entry.x + 3.0,
                 tree_entry.baseline - before.ascent() + before.line_height() / 2.0);
  PositionPainter menu;
  ws.draw(menu);
  PositionPainter::Entry browse_item;
  for (const auto& e : menu.entries) {
    if (e.text == "图片浏览") {
      browse_item = e;
      break;
    }
  }
  check(!browse_item.text.empty(), "图片浏览：文件树右键菜单提供「图片浏览」");
  if (browse_item.text.empty()) return;
  ws.mouse_down(browse_item.x + 3.0,
                browse_item.baseline - menu.ascent() + menu.line_height() / 2.0, false);
  ws.mouse_up(browse_item.x + 3.0,
              browse_item.baseline - menu.ascent() + menu.line_height() / 2.0);
  check(ws.title().find("图片浏览") != std::string::npos,
        "图片浏览：点击文件树右键项打开图片浏览标签");

  // 扫描/解码在后台线程进行：此时界面先显示加载占位，不阻塞 UI 线程。
  PositionPainter loading_frame;
  ws.draw(loading_frame);
  check(std::any_of(loading_frame.entries.begin(), loading_frame.entries.end(),
                    [](const auto& e) { return e.text.find("正在扫描图片…") != std::string::npos; }),
        "图片浏览：后台扫描期间先显示加载占位");
  bool gallery_loaded = false;
  for (int i = 0; i < 3000 && !gallery_loaded; ++i) {
    if (ws.image_browser_tick()) {
      gallery_loaded = true;
    } else {
      std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
  }
  check(gallery_loaded, "图片浏览：后台扫描完成后 tick 通知更新界面");

  ImageRecordingPainter gallery;
  ws.draw(gallery);
  bool saw_alpha = false;
  bool saw_beta = false;
  bool saw_count = false;
  for (const auto& e : gallery.entries) {
    if (e.text == "alpha.png") saw_alpha = true;
    if (e.text == "beta.png") saw_beta = true;
    if (e.text.find("2 张图片") != std::string::npos) saw_count = true;
  }
  check(saw_alpha && saw_beta && saw_count && gallery.image_count >= 2,
        "图片浏览：一次显示多层文件夹中的缩略图与文件数");
  if (!saw_alpha) return;
  int base_thumb_w = 0;
  for (const auto& src : gallery.source_sizes) base_thumb_w = std::max(base_thumb_w, src.first);

  // 高倍缩放后：绘制阶段发起高清缩略图请求 → 后台线程解码 → tick 替换为更高分辨率绘制。
  {
    PositionPainter::Entry zoom_in;
    for (const auto& e : gallery.entries) {
      if (e.text == "+" && e.baseline > 90.0) {
        zoom_in = e;
        break;
      }
    }
    check(!zoom_in.text.empty(), "图片浏览：可见 + 缩放按钮");
    if (!zoom_in.text.empty()) {
      const double zx = zoom_in.x + 2.0;
      const double zy = zoom_in.baseline - gallery.ascent() + gallery.line_height() / 2.0;
      for (int i = 0; i < 14; ++i) {
        ws.mouse_down(zx, zy, false);
        ws.mouse_up(zx, zy);
      }
      bool sharp_ok = false;
      for (int i = 0; i < 1500 && !sharp_ok; ++i) {
        ws.image_browser_tick();
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
        ImageRecordingPainter check;
        ws.draw(check);
        for (const auto& src : check.source_sizes) {
          if (src.first > base_thumb_w * 5 / 4) sharp_ok = true;
        }
      }
      check(sharp_ok, "图片浏览：高倍缩放后后台解码高清缩略图并替换绘制");
    }
  }
  ImageRecordingPainter gallery_after_zoom;
  ws.draw(gallery_after_zoom);

  // 同目录再次打开应复用已有标签，不重复创建。
  const int tabs_before_reopen = ws.tab_count();
  ws.right_click(tree_entry.x + 3.0,
                 tree_entry.baseline - before.ascent() + before.line_height() / 2.0);
  PositionPainter menu2;
  ws.draw(menu2);
  PositionPainter::Entry browse2;
  for (const auto& e : menu2.entries) {
    if (e.text == "图片浏览") {
      browse2 = e;
      break;
    }
  }
  if (!browse2.text.empty()) {
    ws.mouse_down(browse2.x + 3.0,
                  browse2.baseline - menu2.ascent() + menu2.line_height() / 2.0, false);
    ws.mouse_up(browse2.x + 3.0,
                browse2.baseline - menu2.ascent() + menu2.line_height() / 2.0);
  }
  check(ws.tab_count() == tabs_before_reopen && ws.title().find("图片浏览") != std::string::npos,
        "图片浏览：同目录重复打开复用已有标签");

  ImageRecordingPainter& gallery_again = gallery_after_zoom;
  PositionPainter::Entry first_thumb;
  for (const auto& e : gallery_again.entries) {
    if (e.text == "alpha.png" && e.x > 300.0) {
      first_thumb = e;
      break;
    }
  }
  if (first_thumb.text.empty()) {
    check(false, "图片浏览：缩略图标签在浏览区内可见");
    return;
  }
  ws.mouse_down(first_thumb.x + 4.0,
                first_thumb.baseline - gallery_again.ascent() + gallery_again.line_height() / 2.0,
                false);
  ws.mouse_up(first_thumb.x + 4.0,
              first_thumb.baseline - gallery_again.ascent() + gallery_again.line_height() / 2.0);
  check(ws.title().find("alpha.png") != std::string::npos,
        "图片浏览：点击缩略图打开并放大原图");
}

void test_editor_scroll_copy_pixel_equivalence() {
  core::Document doc = core::Document::blank();
  std::string body;
  for (int i = 0; i < 120; ++i) {
    body += "int item_" + std::to_string(i) + " = " + std::to_string(i * 17) +
            ";  // sample line for scroll_copy verification\n";
  }
  doc.insert(0, body);
  const ui::Theme theme = ui::resolve_theme("Solarized Light");
  auto render_full = [&](ui::EditorView& ev, std::vector<unsigned char>& out, bool blit,
                         int steps) {
    cairo_surface_t* s = cairo_image_surface_create(CAIRO_FORMAT_RGB24, 900, 500);
    cairo_t* cr = cairo_create(s);
    ui::CairoPainter cp(cr, 900, 500, 18.0);
    ev.set_metrics(cp.advance(), cp.advance_wide(), cp.line_height(), cp.ascent());
    ev.resize(900, 500);
    ev.set_status_visible(false);
    ev.set_smooth_scroll(false);
    ev.draw(cp, false);
    for (int k = 0; k < steps; ++k) {
      ev.scroll_rows(k % 2 == 0 ? 3 : -1);
      ev.draw(cp, blit);
    }
    cairo_surface_flush(s);
    const int stride = cairo_image_surface_get_stride(s);
    out.assign(cairo_image_surface_get_data(s),
               cairo_image_surface_get_data(s) + stride * 500);
    cairo_destroy(cr);
    cairo_surface_destroy(s);
  };
  ui::EditorView ev_ref(doc, theme);
  ui::EditorView ev_blit(doc, theme);
  std::vector<unsigned char> px_ref, px_blit;
  render_full(ev_ref, px_ref, false, 5);
  render_full(ev_blit, px_blit, true, 5);
  check(px_ref == px_blit, "EditorView scroll_copy 增量平移与整帧重绘像素完全一致");

  // 宽行显示底部横向滚动条（hbar_reserve=14px）时，小步向下/向上 scroll_copy 必须与整帧重绘完全一致，
  // 不能在底边 14px 产生残影或冻结行。
  core::Document wide_doc = core::Document::blank();
  std::string wide_body;
  for (int i = 0; i < 120; ++i) {
    wide_body += "int wide_row_" + std::to_string(i) + " = " + std::string(140, 'A' + (i % 26)) +
                 ";\n";
  }
  wide_doc.insert(0, wide_body);
  auto render_wide = [&](ui::EditorView& ev, std::vector<unsigned char>& out, bool blit,
                         bool& saw_hbar, int& blit_frames) {
    cairo_surface_t* s = cairo_image_surface_create(CAIRO_FORMAT_RGB24, 900, 500);
    cairo_t* cr = cairo_create(s);
    ui::CairoPainter cp(cr, 900, 500, 18.0);
    ev.set_metrics(cp.advance(), cp.advance_wide(), cp.line_height(), cp.ascent());
    ev.resize(900, 500);
    ev.set_status_visible(false);
    ev.set_word_wrap(false);
    ev.set_smooth_scroll(false);
    ev.draw(cp, false);
    saw_hbar = ev.horizontal_scrollbar_visible();
    const double steps[] = {0.1, 0.15, 0.2, -0.1, -0.15, 1.0, -0.25};
    for (const double d : steps) {
      ev.scroll_precise(d);
      ev.draw(cp, blit);
      if (ev.last_frame_update().has_scroll) ++blit_frames;
    }
    cairo_surface_flush(s);
    const int stride = cairo_image_surface_get_stride(s);
    out.assign(cairo_image_surface_get_data(s),
               cairo_image_surface_get_data(s) + stride * 500);
    cairo_destroy(cr);
    cairo_surface_destroy(s);
  };
  ui::EditorView wide_ref(wide_doc, theme);
  ui::EditorView wide_blit(wide_doc, theme);
  std::vector<unsigned char> wpx_ref, wpx_blit;
  bool wide_hbar = false;
  int wide_blits = 0;
  render_wide(wide_ref, wpx_ref, false, wide_hbar, wide_blits);
  wide_blits = 0;
  render_wide(wide_blit, wpx_blit, true, wide_hbar, wide_blits);
  check(wide_hbar && wide_blits >= 5 && wpx_ref == wpx_blit,
        "EditorView 宽行带横向滚动条时小步上下 scroll_copy 与整帧重绘像素完全一致");

  if (running_ci()) {
    // CI runner 的 Cairo/字体回退版本与本地不同，2x 中文抗锯齿像素会有环境差异；
    // 本地仍运行下面的严格像素等价断言，CI 跳过这一条环境敏感检查。
    std::printf("SKIP CI 环境跳过 Retina 2x 中文注释 scroll_copy 严格像素等价检查\n");
    return;
  }

  // Retina 2.0x + 中文注释 + sticky header 进出切换场景，像素必须与整帧重绘完全一致（无横切/残影）
  core::Document zh_doc = core::Document::blank();
  std::string zh_body =
      "namespace ui {\n"
      "\n"
      "/// 独立图片预览标签页：封装预乘 ARGB32 原图、视口裁剪缩放缓存。\n"
      "class ImageTabContent {\n"
      " public:\n";
  for (int i = 0; i < 60; ++i) {
    zh_body += "  /// 第 " + std::to_string(i) + " 行中文注释测试：保持完整不割裂\n";
    zh_body += "  int field_" + std::to_string(i) + " = " + std::to_string(i) + ";\n";
  }
  zh_body += "};\n}\n";
  zh_doc.insert(0, zh_body);
  auto render_retina_sticky = [&](ui::EditorView& ev, std::vector<unsigned char>& out, bool blit,
                                  int* sticky_blits = nullptr) {
    cairo_surface_t* s = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, 1800, 1000);
    cairo_surface_set_device_scale(s, 2.0, 2.0);
    cairo_t* cr = cairo_create(s);
    ui::CairoPainter cp(cr, 900, 500, 15.0);
    ev.set_metrics(cp.advance(), cp.advance_wide(), cp.line_height(), cp.ascent());
    ev.resize(900, 500);
    ev.set_status_visible(false);
    ev.set_smooth_scroll(false);
    ev.draw(cp, false);
    const double deltas[] = {1.3, 2.4, 3.0, -2.5, -2.7, -1.5, 0.8};
    for (const double d : deltas) {
      ev.scroll_precise(d);
      ev.draw(cp, blit);
      if (sticky_blits && ev.last_frame_update().has_scroll &&
          ev.last_frame_update().scroll_rect.y > 0.0) {
        ++(*sticky_blits);
      }
    }
    cairo_surface_flush(s);
    const int stride = cairo_image_surface_get_stride(s);
    out.assign(cairo_image_surface_get_data(s),
               cairo_image_surface_get_data(s) + stride * 1000);
    cairo_destroy(cr);
    cairo_surface_destroy(s);
  };
  ui::EditorView zh_ref(zh_doc, theme);
  ui::EditorView zh_blit(zh_doc, theme);
  std::vector<unsigned char> zpx_ref, zpx_blit;
  int sticky_blits = 0;
  render_retina_sticky(zh_ref, zpx_ref, false);
  render_retina_sticky(zh_blit, zpx_blit, true, &sticky_blits);
  check(sticky_blits >= 2, "Retina 2x Sticky Header 滚动期间 scroll_copy 生效");
  check(zpx_ref == zpx_blit,
        "Retina 2x 中文注释与 Sticky Header 进出切换时 scroll_copy 与整帧重绘像素完全一致");
}

void test_retained_editor_scroll(const fs::path& root) {
  const fs::path f = root / "retained_scroll.cpp";
  {
    std::ofstream out(f);
    for (int i = 0; i < 80; ++i) out << "int line_" << i << " = " << i << ";\n";
  }
  PositionPainter painter;
  ui::Workspace ws(ui::resolve_theme("Solarized Light"));
  ws.set_metrics(painter.advance(), 16.0, painter.line_height(), painter.ascent());
  ws.resize(1280, 860);
  ws.open_path(f.string());

  ui::Rect dmg;
  ws.draw_retained(painter, dmg);
  painter.entries.clear();
  ws.scroll_at(700, 400, 3);
  ws.draw_retained(painter, dmg);
  check(dmg.y >= 80.0 && dmg.h < 800.0,
        "编辑区单滚动走局部脏矩形重绘，不陪跑重绘菜单栏与侧边栏");
}

void test_markdown_link_open_and_image_status_click(const fs::path& root) {
  const fs::path figs = root / "figs";
  fs::create_directories(figs);
  const fs::path png = figs / "fig1_map.png";
  cairo_surface_t* surf = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, 1600, 1200);
  cairo_t* cr = cairo_create(surf);
  cairo_set_source_rgb(cr, 0.3, 0.6, 0.4);
  cairo_paint(cr);
  cairo_destroy(cr);
  cairo_surface_write_to_png(surf, png.string().c_str());
  cairo_surface_destroy(surf);

  const fs::path notes = root / "notes.txt";
  {
    std::ofstream out(notes);
    out << "line1\nline2\nline3 target\nline4\n";
  }
  const fs::path md = root / "report.md";
  {
    std::ofstream out(md);
    out << "Look at ![map](figs/fig1_map.png)\nAnd [notes](notes.txt:3)\n";
  }

  PositionPainter painter;
  ui::Workspace ws(ui::resolve_theme("Solarized Light"));
  ws.set_metrics(painter.advance(), 16.0, painter.line_height(), painter.ascent());
  ws.resize(1280, 860);
  ws.open_path(md.string());
  ws.draw(painter);

  // 把光标移到 Markdown 图片链接的括号内，F12 / Ctrl+Click 应直接打开图片标签页。
  for (int i = 0; i < 18; ++i) {
    ui::KeyEvent r;
    r.key = ui::Key::Right;
    ws.key(r);
  }
  ui::KeyEvent f12;
  f12.key = ui::Key::F12;
  ws.key(f12);
  check(ws.title().find("fig1_map.png") != std::string::npos,
        "Markdown 图片链接 F12 / Ctrl+Click 直接打开对应图片标签页");

  painter.entries.clear();
  ws.draw(painter);
  bool saw_fit_pct = false;
  for (const auto& e : painter.entries) {
    if (e.text.find("1600") != std::string::npos && e.text.find("100%") == std::string::npos &&
        e.baseline > 820.0) {
      saw_fit_pct = true;
    }
  }
  // 点状态栏左端尺寸/缩放文本，切换 Fit <-> 100%。
  ws.mouse_down(320.0, 847.0, false);
  ws.mouse_up(320.0, 847.0);
  painter.entries.clear();
  ws.draw(painter);
  bool saw_100_pct = false;
  for (const auto& e : painter.entries) {
    if (e.text.find("1600") != std::string::npos && e.text.find("100%") != std::string::npos &&
        e.baseline > 820.0) {
      saw_100_pct = true;
    }
  }
  check(saw_fit_pct && saw_100_pct, "点击图片状态栏尺寸/缩放信息可一键切换 Fit 与 100%");

  // 切回 report.md，跳到第二行的 [notes](notes.txt:3) 并按 F12 跳转到第 3 行（offset 12）。
  ws.open_or_focus(md.string());
  {
    ui::KeyEvent home;
    home.key = ui::Key::Home;
    ws.key(home);
    ui::KeyEvent down;
    down.key = ui::Key::Down;
    ws.key(down);
    for (int i = 0; i < 10; ++i) {
      ui::KeyEvent r;
      r.key = ui::Key::Right;
      ws.key(r);
    }
  }
  ws.key(f12);
  check(ws.title().find("notes.txt") != std::string::npos && ws.caret_offset() == 12,
        "Markdown 带行号相对路径链接可打开目标文件并定位到对应行");
}

void test_ipython_data_panel_scrolling() {
  core::IpythonDataSnapshot snap;
  snap.valid = true;
  for (int i = 0; i < 24; ++i) {
    core::IpythonVariable v;
    v.name = "v" + (i < 10 ? std::string("0") : std::string()) + std::to_string(i);
    v.type = "int";
    v.summary = "value = " + std::to_string(i);
    snap.variables.push_back(v);
  }
  snap.figures.push_back({"figures/fig_0001.png"});
  snap.figures.push_back({"figures/fig_0002.png"});
  ui::Theme theme = ui::resolve_theme("Solarized Light");

  class HoverPainter : public PositionPainter {
   public:
    void fill(ui::Rect r, ui::Color c) override { fills.emplace_back(r, c); }
    std::vector<std::pair<ui::Rect, ui::Color>> fills;
  };
  const auto hover_fill_count = [&](const HoverPainter& painter) {
    return std::count_if(painter.fills.begin(), painter.fills.end(), [&](const auto& f) {
      return f.second.r == theme.hover.r && f.second.g == theme.hover.g &&
             f.second.b == theme.hover.b && f.second.a == theme.hover.a;
    });
  };

  ui::DataPanel panel;
  panel.set_metrics(8, 16, 20, 15);
  panel.resize({0, 0, 240, 300});
  panel.set_visible(true);
  panel.set_snapshot(snap);
  PositionPainter painter;
  panel.draw(painter, theme);
  const auto has_entry = [&](const PositionPainter& p, const std::string& needle) {
    return std::any_of(p.entries.begin(), p.entries.end(),
                       [&](const auto& e) { return e.text == needle; });
  };
  check(has_entry(painter, "v00") && !has_entry(painter, "v23"),
        "数据面板：列表超出可视高度时只绘制可见变量行");
  const auto entry_cy = [&](const PositionPainter& p, const std::string& text) {
    for (const auto& e : p.entries) {
      if (e.text == text) return e.baseline - p.ascent() + p.line_height() / 2;
    }
    return -1.0;
  };
  const double v00_y = entry_cy(painter, "v00");
  const double v00_summary_y = entry_cy(painter, "value = 0");
  check(v00_y > 0 && v00_summary_y > v00_y, "数据面板：变量名与摘要行均绘制");
  const ui::DataPanelHit hit_main = panel.mouse_down(20, v00_y);
  const ui::DataPanelHit hit_summary = panel.mouse_down(20, v00_summary_y);
  check(hit_main.kind == ui::DataPanelHit::Kind::Variable && hit_main.index == 0 &&
            hit_summary.kind == ui::DataPanelHit::Kind::Variable && hit_summary.index == 0,
        "数据面板：变量主行与摘要行点击都映射到同一变量");
  HoverPainter no_hover;
  panel.draw(no_hover, theme);
  check(hover_fill_count(no_hover) == 0, "数据面板：无悬停时不绘制行高亮");
  panel.mouse_move(20, v00_y);
  HoverPainter with_hover;
  panel.draw(with_hover, theme);
  check(hover_fill_count(with_hover) > 0, "数据面板：鼠标悬停变量行时绘制高亮");
  panel.set_snapshot(snap);
  HoverPainter restored_hover;
  panel.draw(restored_hover, theme);
  check(hover_fill_count(restored_hover) > 0,
        "数据面板：快照刷新时同索引悬停高亮保持不变");
  core::IpythonDataSnapshot no_vars = snap;
  no_vars.variables.clear();
  panel.set_snapshot(no_vars);
  HoverPainter dropped_hover;
  panel.draw(dropped_hover, theme);
  check(hover_fill_count(dropped_hover) == 0,
        "数据面板：快照刷新后悬停项不存在时清除高亮");
  panel.set_snapshot(snap);

  painter.entries.clear();
  panel.set_smooth_scroll(false);
  panel.scroll(100);
  panel.draw(painter, theme);
  check(has_entry(painter, "v23") && !has_entry(painter, "v00") &&
            has_entry(painter, "图 2  figures/fig_0002.png"),
        "数据面板：滚轮滚动列表后显示后续变量与图项");

  panel.resize({0, 0, 240, 1800});
  panel.clear();
  panel.set_snapshot(snap);
  PositionPainter tall;
  panel.draw(tall, theme);
  const double fig_row_y = entry_cy(tall, "图 1  figures/fig_0001.png");
  check(fig_row_y > 0, "数据面板：高面板下列出图项");
  const ui::DataPanelHit fig_hit = panel.mouse_down(20, fig_row_y);
  check(fig_hit.kind == ui::DataPanelHit::Kind::Figure && fig_hit.index == 0,
        "数据面板：点击图项映射到对应图序号");

  core::IpythonVariable var;
  var.name = "long";
  var.type = "DataFrame";
  var.shape = "(60, 2)";
  var.summary = "long table";
  for (int i = 0; i < 60; ++i) {
    var.preview += "row_" + (i < 10 ? std::string("0") : std::string()) + std::to_string(i) +
                   "    " + std::to_string(i * 10) + "\n";
  }
  std::unique_ptr<ui::TabContent> preview = ui::make_data_preview_tab_content(var);
  preview->set_metrics(8, 16, 20, 15);
  preview->place({0, 0, 420, 280});
  check(preview->kind() == ui::TabKind::DataPreview && preview->is_virtual() &&
            preview->key() == "ipython-var:long" &&
            preview->title() == "long  [DataFrame]",
        "数据面板：变量预览标签 key/标题/只读虚拟属性正确");
  PositionPainter vp;
  preview->draw(vp, theme, {0, 0, 420, 280}, false);
  const auto preview_has = [&](const std::string& needle) {
    return std::any_of(vp.entries.begin(), vp.entries.end(),
                       [&](const auto& e) { return e.text.find(needle) != std::string::npos; });
  };
  check(preview_has("变量：long") && preview_has("类型：DataFrame") &&
            preview_has("形状：(60, 2)") && preview_has("row_00"),
        "数据面板：变量预览绘制头部元信息与表格起始行");
  vp.entries.clear();
  preview->set_smooth_scroll(false);
  check(preview->scroll(12, false, false, 0, 0) && preview->scroll_pos() > 0.0,
        "数据面板：变量预览支持鼠标滚轮滚动");
  preview->draw(vp, theme, {0, 0, 420, 280}, false);
  check(preview_has("row_0") && !preview_has("row_00"),
        "数据面板：变量预览滚动后显示后续表格行");
  const double before_key = preview->scroll_pos();
  ui::KeyEvent down;
  down.key = ui::Key::Down;
  preview->key(down);
  check(preview->scroll_pos() > before_key, "数据面板：变量预览支持方向键滚动");

  core::IpythonVariable wide;
  wide.name = "wide";
  wide.type = "DataFrame";
  wide.preview = std::string(20000, 'x');
  std::unique_ptr<ui::TabContent> wide_preview = ui::make_data_preview_tab_content(wide);
  wide_preview->set_metrics(8, 16, 20, 15);
  wide_preview->place({0, 0, 420, 200});
  PositionPainter wide_painter;
  wide_preview->draw(wide_painter, theme, {0, 0, 420, 200}, false);
  bool long_line_ok = false;
  for (const auto& entry : wide_painter.entries) {
    if (entry.text.find("xxxx") != std::string::npos) {
      long_line_ok = entry.text.size() <= 64;
      break;
    }
  }
  check(long_line_ok, "数据面板：超长表格行按 pane 宽度裁剪前缀");
}

void test_ipython_data_panel_ui(const fs::path& root) {
  const fs::path project = root / "ipython-data-ui";
  const fs::path script = project / "main.py";
  write_file(script, "x = 1\n");
  const auto make_png = [](const fs::path& path) {
    std::error_code ec;
    fs::create_directories(path.parent_path(), ec);
    cairo_surface_t* surf = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, 120, 80);
    cairo_t* cr = cairo_create(surf);
    cairo_set_source_rgb(cr, 0.2, 0.5, 0.7);
    cairo_paint(cr);
    cairo_destroy(cr);
    const bool ok =
        cairo_surface_write_to_png(surf, path.string().c_str()) == CAIRO_STATUS_SUCCESS;
    cairo_surface_destroy(surf);
    return ok;
  };

  PositionPainter base;
  MemoryClipboard ro_clip;
  ro_clip.value = "TREE_SENTINEL";
  ui::Workspace ws(ui::resolve_theme("Solarized Light"));
  ws.set_metrics(base.advance(), 16.0, base.line_height(), base.ascent());
  ws.resize(1280, 860);
  ws.set_clipboard(&ro_clip);
  ws.tool_checker = [](const std::string& cmd) {
    return cmd.find(" -m IPython") != std::string::npos;
  };
  ws.open_folder(core::from_path(project));
  ws.open_path(core::from_path(script));

  const auto shown = [&](std::string_view needle) {
    PositionPainter p;
    ws.draw(p);
    return std::any_of(p.entries.begin(), p.entries.end(), [&](const auto& e) {
      return e.text.find(needle) != std::string::npos;
    });
  };
  const auto click_entry = [&](const std::string& needle, bool exact, double max_x) {
    PositionPainter p;
    ws.draw(p);
    for (const auto& e : p.entries) {
      const bool match = exact ? e.text == needle : e.text.find(needle) != std::string::npos;
      if (!match || e.x >= max_x) continue;
      const double cy = e.baseline - p.ascent() + p.line_height() / 2;
      ws.mouse_down(e.x + 2, cy, false);
      ws.mouse_up(e.x + 2, cy);
      return true;
    }
    return false;
  };
  const auto click_dock = [&](const std::string& needle, bool exact) {
    PositionPainter p;
    ws.draw(p);
    const ui::Rect dr = ws.ipython_data_rect();
    if (dr.empty()) return false;
    for (const auto& e : p.entries) {
      const bool match = exact ? e.text == needle : e.text.find(needle) != std::string::npos;
      if (!match) continue;
      const double cy = e.baseline - p.ascent() + p.line_height() / 2;
      if (e.x < dr.x || e.x > dr.right() || cy < dr.y || cy > dr.bottom()) continue;
      ws.mouse_down(e.x + 2, cy, false);
      ws.mouse_up(e.x + 2, cy);
      return true;
    }
    return false;
  };
  ui::KeyEvent data_key;
  data_key.ctrl = true;
  data_key.shift = true;
  data_key.code = 'x';

  check(!ws.ipython_panel_visible() && ws.ipython_dock_rect().empty(),
        "数据面板：右侧 IPython dock 默认隐藏");
  check(ws.ipython_bridge_dir().empty(), "数据面板：未启动 IPython 时桥接目录为空");
  check(!ws.data_tick(), "数据面板：未启动 IPython 时 data_tick 安全返回 false");
  {
    ui::KeyEvent explorer_key;
    explorer_key.ctrl = true;
    explorer_key.shift = true;
    explorer_key.code = 'e';
    ws.key(explorer_key);
    check(ws.sidebar_focused(), "数据面板：测试前置资源管理器获得焦点");
    ws.key(data_key);
    check(shown("在 IPython 中运行代码后") &&
              ws.ipython_panel_visible() &&
              ws.focus_area() == ui::Workspace::FocusArea::Ipython &&
              ro_clip.value == "TREE_SENTINEL",
          "数据面板：资源管理器焦点下 Ctrl+Shift+X 打开右侧 IPython 面板且不误剪切文件");
    std::string ipy_dir;
    check(ws.ipython_wants_start(ipy_dir) && fs::path(ipy_dir) == project,
          "数据面板：首次打开面板启动专用 IPython 控制台");
    ws.ipython_set_running(true);
    std::string startup_in;
    ws.ipython_take_input(startup_in);
    ws.key(data_key);
    check(!shown("在 IPython 中运行代码后"),
          "数据面板：再次按 Ctrl+Shift+X 收起右侧 IPython 面板");
    check(!ws.ipython_panel_visible() && ws.focus_area() == ui::Workspace::FocusArea::Editor,
          "数据面板：关闭右侧面板后焦点回到编辑器");
  }

  check(click_python_activity(ws) && shown("在 IPython 中运行代码后") &&
            shown("「在 IPython 中运行当前文件」") && ws.ipython_panel_visible(),
        "数据面板：活动栏第 5 个图标打开右侧 IPython 面板并显示空状态提示");
  check(click_python_activity(ws) && !shown("在 IPython 中运行代码后"),
        "数据面板：再次点击当前 IPython 图标收起右侧面板");
  check(click_entry("视图", true, 2000) && click_entry("IPython 面板", true, 2000) &&
            shown("在 IPython 中运行代码后"),
        "数据面板：视图菜单入口打开右侧 IPython 面板");
  check(click_python_activity(ws) && !shown("在 IPython 中运行代码后"),
        "数据面板：视图菜单打开后可用活动栏图标收起");

  ws.toggle_repl();
  const std::string bridge_utf8 = ws.ipython_bridge_dir();
  const fs::path bridge = core::to_path(bridge_utf8);
  check(ws.ipython_bridge_active() && !bridge_utf8.empty() &&
            bridge == core::to_path(core::ipython_bridge_dir(core::from_path(project))),
        "数据面板：启动 IPython 后获得对应工作区桥接目录");
  std::error_code ec;
  fs::create_directories(bridge / "figures", ec);
  fs::remove(bridge / "snapshot.json", ec);
  const std::string snap1 = R"JSON({"version":1,"vars":[
    {"name":"df","type":"DataFrame","shape":"(3, 2)","summary":"df summary rows=3","preview":"   a   b\n0  1   4\n1  中文 5\n2  3   6"},
    {"name":"alpha","type":"int","shape":"","summary":"alpha = 42","preview":""}
  ],"figures":[{"file":"figures/fig_0001.png"}],"error":""})JSON";
  write_file(bridge / "snapshot.json", snap1);
  check(make_png(bridge / "figures" / "fig_0001.png"), "数据面板：生成测试用 PNG 图");
  check(ws.data_tick(), "数据面板：data_tick 检测到新快照并请求重绘");
  {
    const auto& snap = ws.ipython_data_snapshot();
    check(snap.valid && snap.variables.size() == 2 && snap.figures.size() == 1 &&
              snap.variables[0].name == "df" && snap.variables[0].type == "DataFrame" &&
              snap.variables[0].shape == "(3, 2)" && !snap.variables[0].preview.empty() &&
              snap.variables[1].name == "alpha" && snap.variables[1].type == "int" &&
              snap.figures[0].file == "figures/fig_0001.png",
          "数据面板：解析快照得到 2 个变量与 1 张图");
  }
  check(!ws.data_tick(), "数据面板：快照未变化时 data_tick 不重复解析且返回 false");

  check(shown("IPython 数据") && shown("变量 (2)") && shown("图 (1)") &&
            ws.ipython_panel_visible(),
        "数据面板：右侧 IPython 面板绘制标题与变量/图数量");
  check(shown("df") && shown("DataFrame") && shown("(3, 2)") && shown("alpha") &&
            shown("int") && shown("alpha = 42") && shown("fig_0001.png"),
        "数据面板：列出变量名/类型/形状/摘要与图文件名");
  check(click_python_activity(ws) && !shown("变量 (2)"),
        "数据面板：数据图标再次点击收起右侧 IPython 面板");
  ws.set_focus(ui::Workspace::FocusArea::Editor);
  ws.key(data_key);
  check(shown("变量 (2)"), "数据面板：Ctrl+Shift+X 打开右侧 IPython 面板");
  ws.key(data_key);
  check(!shown("变量 (2)"), "数据面板：Ctrl+Shift+X 再次按下收起右侧 IPython 面板");
  ws.key(data_key);
  check(shown("变量 (2)"), "数据面板：Ctrl+Shift+X 可重新展开右侧 IPython 面板");

  const int tabs_before = ws.tab_count();
  check(click_dock("df", true), "数据面板：变量行可点击命中");
  check(ws.tab_count() == tabs_before + 1 &&
            ws.title().find("df  [DataFrame]") != std::string::npos,
        "数据面板：点击变量打开只读预览标签，标题含变量名与类型");
  check(shown("变量：df") && shown("类型：DataFrame") && shown("形状：(3, 2)") &&
            shown("摘要：df summary rows=3") && shown("a   b") && shown("0  1   4") &&
            shown("中文"),
        "数据面板：变量预览显示头部元信息与表格列名/行值/宽字符");
  ro_clip.value = "PASTE_LEAK";
  const auto key_of = [](ui::Key k) {
    ui::KeyEvent ev;
    ev.key = k;
    return ev;
  };
  const auto ctrl_of = [](char code) {
    ui::KeyEvent ev;
    ev.ctrl = true;
    ev.code = code;
    return ev;
  };
  ws.key(key_of(ui::Key::Enter));
  ws.key(key_of(ui::Key::Backspace));
  ws.key(key_of(ui::Key::Tab));
  ws.key(key_of(ui::Key::Delete));
  {
    ui::KeyEvent ch;
    ch.code = 'a';
    ch.text = "a";
    ws.key(ch);
  }
  ws.text("MUTATED");
  ws.key(ctrl_of('z'));
  ws.key(ctrl_of('y'));
  ws.key(ctrl_of('a'));
  ws.key(ctrl_of('v'));
  ws.key(ctrl_of('x'));
  ws.key(ctrl_of('/'));
  check(shown("0  1   4") && shown("a   b") &&
            ws.title().find("df  [DataFrame]") != std::string::npos &&
            !ws.dirty(),
        "数据面板：变量预览对 Enter/Backspace/Tab/字符/Ctrl+Z/Ctrl+A/Ctrl+V 保持只读");
  const int tabs_before_close = ws.tab_count();
  ws.key(ctrl_of('w'));
  check(ws.tab_count() == tabs_before_close - 1 &&
            ws.title().find("main.py") != std::string::npos && !shown("保存并关闭") &&
            !shown("有改动没保存"),
        "数据面板：关闭变量预览标签不出现未保存确认");
  check(click_dock("df", true) && ws.tab_count() == tabs_before + 1 &&
            ws.title().find("df  [DataFrame]") != std::string::npos,
        "数据面板：关闭后可重新打开变量预览标签");
  check(click_dock("df", true) && ws.tab_count() == tabs_before + 1 &&
            ws.title().find("df  [DataFrame]") != std::string::npos,
        "数据面板：再次点击同一变量复用预览标签而不重复打开");
  check(click_dock("alpha", true) && ws.tab_count() == tabs_before + 2 &&
            ws.title().find("alpha  [int]") != std::string::npos,
        "数据面板：点击无 preview 变量打开预览标签");
  check(shown("变量：alpha") && shown("类型：int") && shown("摘要：alpha = 42") &&
            shown("无表格预览"),
        "数据面板：无 preview 变量显示类型/摘要与无表格预览");
  check(click_dock("alpha", true) && ws.tab_count() == tabs_before + 2,
        "数据面板：再次点击同一无 preview 变量仍复用标签");

  class ImagePainter : public PositionPainter {
   public:
    void image(ui::Rect, const unsigned char*, int sw, int sh) override {
      ++images;
      last_w = sw;
      last_h = sh;
    }
    int images = 0;
    int last_w = 0;
    int last_h = 0;
  };
  const int tabs_before_fig = ws.tab_count();
  check(click_dock("fig_0001.png", false) &&
            ws.tab_count() == tabs_before_fig + 1 &&
            ws.title().find("fig_0001.png") != std::string::npos,
        "数据面板：点击图项打开图片预览标签");
  // 模拟桥接脚本在 cell 结束输出的内嵌图标记：图应作为终端输出的一部分插入。
  ws.ipython_feed("\x1b]7777;quanta-image;figures/fig_0001.png\x1f" "120\x1f" "80\x07");
  ImagePainter img;
  ws.draw(img);
  check(img.images >= 2 && img.last_w == 120 && img.last_h == 80,
        "图项打开的 PNG 与 IPython 终端内嵌图都能解码并绘制");
  ws.ipython_feed("\x1b[2J\x1b[H");
  ImagePainter cleared;
  ws.draw(cleared);
  // clear 清掉的是终端行内嵌图；打开的图标签（以及 Windows 控制台顶部自动图预览）保留。
  check(cleared.images < img.images && cleared.images >= 1,
        "IPython 执行 clear 清屏时内嵌图一并清掉");
  // Windows 本地 ConPTY 不保证透传 OSC 7777：快照轮询必须能独立把新图内嵌进 IPython 终端。
  {
    const std::string snap2 = R"JSON({"version":1,"vars":[
      {"name":"df","type":"DataFrame","shape":"(3, 2)","summary":"df summary rows=3","preview":"   a   b\n0  1   4\n1  中文 5\n2  3   6"}
    ],"figures":[{"file":"figures/fig_0002.png"}],"error":""})JSON";
    write_file(bridge / "snapshot.json", snap2);
    check(make_png(bridge / "figures" / "fig_0002.png"), "数据面板：生成第二张测试 PNG 图");
    check(ws.data_tick(), "数据面板：快照新增图触发 data_tick");
#ifndef _WIN32
    ImagePainter inline_fig;
    ws.draw(inline_fig);
    check(inline_fig.images >= 2, "快照新增图自动内嵌到 IPython 终端（不依赖 OSC 标记）");
#endif
    // 恢复原快照，后续“图文件缺失”测试仍以 fig_0001.png 为当前图。
    write_file(bridge / "snapshot.json", snap1);
    ws.data_tick();
  }

  fs::remove(bridge / "figures" / "fig_0001.png", ec);
  const int tabs_before_missing = ws.tab_count();
  check(click_dock("fig_0001.png", false) &&
            ws.tab_count() == tabs_before_missing &&
            ws.title().find("fig_0001.png") != std::string::npos &&
            shown("图文件已不存在"),
        "数据面板：图文件缺失时提示且不新建坏标签");

  const std::string snap2 = R"JSON({"version":1,"vars":[
    {"name":"df","type":"DataFrame","shape":"(3, 2)","summary":"df summary rows=3","preview":"   a   b\n0  1   4\n1  中文 5\n2  3   6"},
    {"name":"alpha","type":"int","shape":"","summary":"alpha = 99","preview":""},
    {"name":"gamma","type":"float","shape":"","summary":"gamma = 3.5","preview":""}
  ],"figures":[{"file":"figures/fig_0001.png"}],"error":""})JSON";
  write_file(bridge / "snapshot.json", snap2);
  check(ws.data_tick(), "数据面板：改写 snapshot 后 data_tick 检测到变化");
  {
    const auto& snap = ws.ipython_data_snapshot();
    const auto find_var = [](const core::IpythonDataSnapshot& s,
                             const std::string& name) -> const core::IpythonVariable* {
      for (const auto& v : s.variables)
        if (v.name == name) return &v;
      return nullptr;
    };
    const core::IpythonVariable* alpha = find_var(snap, "alpha");
    check(snap.variables.size() == 3 && alpha && alpha->summary == "alpha = 99" &&
              find_var(snap, "gamma") != nullptr,
          "数据面板：刷新后快照包含新增变量与更新后的值");
  }
  check(shown("gamma") && shown("alpha = 99"),
        "数据面板：数据刷新后侧栏重绘新变量与新摘要");
  check(!ws.data_tick(), "数据面板：刷新后未再变化时 data_tick 返回 false");
  const int tabs_before_refresh_click = ws.tab_count();
  check(click_dock("alpha", true) &&
            ws.tab_count() == tabs_before_refresh_click &&
            ws.title().find("alpha  [int]") != std::string::npos &&
            shown("摘要：alpha = 99"),
        "数据面板：刷新后再次点击同变量复用预览标签并更新内容");

  const std::string same_a =
      R"JSON({"version":1,"vars":[{"name":"alpha","type":"int","summary":"alpha = 1"}],"figures":[],"error":""})JSON";
  const std::string same_b =
      R"JSON({"version":1,"vars":[{"name":"alpha","type":"int","summary":"alpha = 2"}],"figures":[],"error":""})JSON";
  const fs::path snapshot_path = bridge / "snapshot.json";
  write_file(snapshot_path, same_a);
  check(ws.data_tick() && shown("alpha = 1") && shown("摘要：alpha = 1"),
        "数据面板：快照变化后自动刷新侧栏与已打开的变量预览");
  std::error_code mtime_ec;
  const auto saved_mtime = fs::last_write_time(snapshot_path, mtime_ec);
  const auto saved_size = fs::file_size(snapshot_path, mtime_ec);
  write_file(snapshot_path, same_b);
  fs::last_write_time(snapshot_path, saved_mtime, mtime_ec);
  check(!mtime_ec && fs::file_size(snapshot_path, mtime_ec) == saved_size &&
            fs::last_write_time(snapshot_path, mtime_ec) == saved_mtime,
        "数据面板：测试前置快照保持同大小同 mtime");
  check(ws.data_tick(), "数据面板：同大小同 mtime 的内容变更仍能检测到");
  {
    const auto& snap = ws.ipython_data_snapshot();
    check(snap.valid && snap.variables.size() == 1 &&
              snap.variables[0].summary == "alpha = 2" && shown("alpha = 2") &&
              shown("摘要：alpha = 2"),
          "数据面板：同大小同 mtime 更新后摘要与已打开预览刷新");
  }
  check(!ws.data_tick(), "数据面板：同内容重复 data_tick 返回 false 且不再重绘");

  write_file(snapshot_path, std::string(600 * 1024, ' '));
  check(ws.data_tick(), "数据面板：超过 512KB 的 snapshot 不读入并报错");
  {
    const auto& big = ws.ipython_data_snapshot();
    check(!big.valid && big.error.find("512KB") != std::string::npos &&
              big.variables.empty() && big.figures.empty(),
          "数据面板：超大快照产生明确错误且不解析内容");
  }
  check(shown("快照解析失败"), "数据面板：超大快照错误显示在面板中");
  check(!ws.data_tick(), "数据面板：超大快照未变化时 data_tick 返回 false");

  write_file(bridge / "snapshot.json", "{not valid json");
  check(ws.data_tick(), "数据面板：非法 JSON 触发刷新而不崩溃");
  {
    const auto& bad = ws.ipython_data_snapshot();
    check(!bad.valid && !bad.error.empty() && bad.variables.empty() &&
              bad.figures.empty(),
          "数据面板：解析失败时保留错误状态并清空旧变量");
  }
  check(shown("快照解析失败"), "数据面板：解析失败显示错误行");
  check(!ws.data_tick(), "数据面板：错误快照未变化时 data_tick 返回 false");

  fs::remove(bridge / "snapshot.json", ec);
  check(ws.data_tick(), "数据面板：删除 snapshot 后 data_tick 清空状态并请求重绘");
  {
    const auto& gone = ws.ipython_data_snapshot();
    check(!gone.valid && gone.error.empty() && gone.variables.empty() &&
              gone.figures.empty(),
          "数据面板：snapshot 缺失时清空变量与图");
  }
  check(shown("在 IPython 中运行代码后"), "数据面板：snapshot 缺失后回到空状态提示");
  check(!ws.data_tick(), "数据面板：快照缺失且未变化时 data_tick 返回 false");

  write_file(bridge / "snapshot.json", snap1);
  check(ws.data_tick(), "数据面板：切换工作区前重新写入有效快照");
  const fs::path other = root / "ipython-data-other";
  write_file(other / "main.py", "y = 2\n");
  ws.open_folder(core::from_path(other));
  check(ws.ipython_bridge_dir().empty() && !fs::exists(bridge / "snapshot.json") &&
            ws.ipython_data_snapshot().variables.empty() &&
            !ws.ipython_data_snapshot().valid,
        "数据面板：切换工作区清空桥目录与旧快照数据");
  check(!ws.data_tick() && shown("在 IPython 中运行代码后"),
        "数据面板：切换工作区后 data_tick 安全返回并显示空状态");

  {
    const fs::path plain_project = root / "ipython-data-plain";
    write_file(plain_project / "main.py", "z = 3\n");
    PositionPainter bp;
    ui::Workspace plain(ui::Theme{});
    plain.set_metrics(bp.advance(), 16.0, bp.line_height(), bp.ascent());
    plain.resize(1280, 860);
    plain.tool_checker = [](const std::string&) { return false; };
    plain.open_folder(core::from_path(plain_project));
    plain.open_path(core::from_path(plain_project / "main.py"));
    plain.toggle_repl();
    check(plain.ipython_bridge_dir().empty() && !plain.ipython_bridge_active(),
          "数据面板：纯 Python 回退时不安装桥接目录");
    check(!plain.data_tick(), "数据面板：纯 Python 回退时 data_tick 安全返回 false");
    PositionPainter pp;
    plain.draw(pp);
    const bool hint = std::any_of(pp.entries.begin(), pp.entries.end(), [](const auto& e) {
      return e.text.find("在 IPython 中运行代码后") != std::string::npos;
    });
    check(hint && plain.ipython_data_snapshot().variables.empty() &&
              !plain.ipython_data_snapshot().valid,
          "数据面板：纯 Python 回退时数据面板显示空状态提示");
  }

  {
    const fs::path cmd_project = root / "ipython-data-command";
    write_file(cmd_project / "main.py", "w = 4\n");
    const fs::path keybindings = core::to_path(ui::keybindings_path());
    std::error_code kbec;
    fs::create_directories(keybindings.parent_path(), kbec);
    write_file(keybindings, R"({"bindings":{"view.data":"ctrl+alt+shift+j"}})");
    {
      PositionPainter kp;
      ui::Workspace cmd(ui::Theme{});
      cmd.set_metrics(kp.advance(), 16.0, kp.line_height(), kp.ascent());
      cmd.resize(1280, 860);
      cmd.open_folder(core::from_path(cmd_project));
      ui::KeyEvent bind;
      bind.ctrl = true;
      bind.alt = true;
      bind.shift = true;
      bind.code = 'j';
      cmd.key(bind);
      PositionPainter open_p;
      cmd.draw(open_p);
      const bool opened = std::any_of(open_p.entries.begin(), open_p.entries.end(),
                                      [](const auto& e) {
                                        return e.text.find("在 IPython 中运行代码后") !=
                                               std::string::npos;
                                      });
      cmd.key(bind);
      PositionPainter close_p;
      cmd.draw(close_p);
      const bool closed = std::none_of(close_p.entries.begin(), close_p.entries.end(),
                                       [](const auto& e) {
                                         return e.text.find("在 IPython 中运行代码后") !=
                                                std::string::npos;
                                       });
      check(opened && closed, "数据面板：view.data 命令可经用户键位打开/收起右侧 IPython 面板");
    }
    fs::remove(keybindings, kbec);
  }
}

void test_ipython_spyder_panels(const fs::path& root) {
  const fs::path project = root / "ipy-spyder-panels";
  const fs::path script = project / "main.py";
  write_file(script, "x = 1\n");
  const auto make_png = [](const fs::path& path, double r, double g, double b) {
    std::error_code ec;
    fs::create_directories(path.parent_path(), ec);
    cairo_surface_t* surf = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, 160, 100);
    cairo_t* cr = cairo_create(surf);
    cairo_set_source_rgb(cr, r, g, b);
    cairo_paint(cr);
    cairo_destroy(cr);
    const bool ok = cairo_surface_write_to_png(surf, path.string().c_str()) == CAIRO_STATUS_SUCCESS;
    cairo_surface_destroy(surf);
    return ok;
  };

  class RecordingClipboard : public ui::Clipboard {
   public:
    std::string value;
    std::string image;
    std::string get() override { return value; }
    void set(std::string_view text) override { value = std::string(text); }
    std::string get_image() override { return image; }
    void set_image(std::string_view png) override { image = std::string(png); }
  };

  class ImageCountingPainter : public PositionPainter {
   public:
    void image(ui::Rect, const unsigned char*, int, int) override { ++images; }
    int images = 0;
  };

  PositionPainter base;
  RecordingClipboard clip;
  ui::Workspace ws(ui::resolve_theme("Solarized Light"));
  ws.set_metrics(base.advance(), 16.0, base.line_height(), base.ascent());
  ws.resize(1280, 860);
  ws.set_clipboard(&clip);
  ws.tool_checker = [](const std::string& cmd) {
    return cmd.find(" -m IPython") != std::string::npos;
  };
  ws.open_folder(core::from_path(project));
  ws.open_path(core::from_path(script));

  const auto shown = [&](std::string_view needle) {
    PositionPainter p;
    ws.draw(p);
    return std::any_of(p.entries.begin(), p.entries.end(), [&](const auto& e) {
      return e.text.find(needle) != std::string::npos;
    });
  };
  const auto header_rect = [&]() {
    const ui::Rect dock = ws.ipython_dock_rect();
    const ui::Rect data = ws.ipython_data_rect();
    const double top = data.empty() ? dock.y : data.bottom();
    const double bottom = ws.ipython_console_rect().y;
    return ui::Rect{dock.x, top, dock.w, std::max(0.0, bottom - top)};
  };
  const auto click_text = [&](const std::string& needle, bool exact, bool double_click, int which,
                              const std::function<bool(double, double)>& where) {
    PositionPainter p;
    ws.draw(p);
    std::vector<std::pair<double, double>> hits;
    for (const auto& e : p.entries) {
      const bool match = exact ? e.text == needle : e.text.find(needle) != std::string::npos;
      if (!match) continue;
      const double cy = e.baseline - p.ascent() + p.line_height() / 2;
      if (where && !where(e.x + 2, cy)) continue;
      hits.emplace_back(e.x + 2, cy);
    }
    if (which < 0 || which >= static_cast<int>(hits.size())) return false;
    const auto hit = hits[static_cast<size_t>(which)];
    ws.mouse_down(hit.first, hit.second, false, false, false, double_click);
    ws.mouse_up(hit.first, hit.second);
    return true;
  };
  const auto click_in_data = [&](const std::string& needle, bool exact, bool double_click = false,
                                 int which = 0) {
    const ui::Rect dr = ws.ipython_data_rect();
    return click_text(needle, exact, double_click, which, [&](double x, double y) {
      return !dr.empty() && x >= dr.x && x <= dr.right() && y >= dr.y && y <= dr.bottom();
    });
  };
  const auto click_in_header = [&](const std::string& needle, bool exact,
                                   bool double_click = false, int which = 0) {
    return click_text(needle, exact, double_click, which, [&](double, double y) {
      const ui::Rect hr = header_rect();
      return !hr.empty() && y >= hr.y && y < hr.bottom();
    });
  };

  ui::KeyEvent toggle;
  toggle.ctrl = true;
  toggle.shift = true;
  toggle.code = 'x';
  ws.key(toggle);
  check(ws.ipython_panel_visible() && ws.ipython_console_count() == 1 &&
            ws.ipython_console_title(0) == "IPython" && ws.ipython_shell_id_at(0) > 0 &&
            ws.active_ipython_index() == 0,
        "多控制台：打开面板创建默认 IPython 控制台");
  std::string dir0;
  std::string cmd0;
  check(ws.ipython_wants_start_at(0, dir0, cmd0) &&
            cmd0.find("QUANTA_BRIDGE_DIR=") != std::string::npos,
        "多控制台：默认控制台请求启动并注入桥接目录");
  ws.ipython_set_running_at(0, true);
  std::string startup0;
  ws.ipython_take_input_at(0, startup0);
  const int sid0 = ws.ipython_shell_id_at(0);
  const std::string base_bridge = core::ipython_bridge_dir(core::from_path(project));
  check(ws.ipython_bridge_dir() == base_bridge, "多控制台：默认控制台沿用工作区桥接目录");

  check(click_in_header("+", true), "多控制台：控制台栏有新建按钮");
  check(ws.ipython_console_count() == 2 && ws.active_ipython_index() == 1 &&
            ws.ipython_console_title(1) == "IPython 2",
        "多控制台：点击 + 新建独立控制台并切到新标签");
  const int sid1 = ws.ipython_shell_id_at(1);
  std::string dir1;
  std::string cmd1;
  check(sid1 > 0 && sid1 != sid0 && ws.ipython_wants_start_at(1, dir1, cmd1) &&
            cmd1.find("QUANTA_BRIDGE_DIR=") != std::string::npos,
        "多控制台：每个控制台有独立 shell id 与启动命令");
  const std::string bridge2 = ws.ipython_bridge_dir();
  check(bridge2 == base_bridge + "/console_" + std::to_string(sid1) && bridge2 != base_bridge,
        "多控制台：新控制台使用独立桥接/快照目录");
  ws.ipython_set_running_at(1, true);
  std::string startup1;
  ws.ipython_take_input_at(1, startup1);

  const fs::path b1 = core::to_path(base_bridge);
  const fs::path b2 = core::to_path(bridge2);
  std::error_code ec;
  fs::create_directories(b1 / "figures", ec);
  fs::create_directories(b2 / "figures", ec);
  write_file(b1 / "snapshot.json",
             R"J({"version":1,"vars":[{"name":"only_first","type":"int","summary":"first = 1"}],"figures":[],"error":""})J");
  write_file(b2 / "snapshot.json",
             R"J({"version":1,"vars":[{"name":"only_second","type":"int","summary":"second = 2"}],"figures":[],"error":""})J");
  check(ws.data_tick() && shown("second = 2") && !shown("first = 1"),
        "多控制台：变量面板显示当前控制台快照");
  check(click_in_header("IPython", true), "多控制台：点击标签切换到第一个控制台");
  check(ws.active_ipython_index() == 0 && ws.ipython_shell_id() == sid0 &&
            ws.ipython_bridge_dir() == base_bridge,
        "多控制台：标签切换恢复对应 shell 与桥接目录");
  check(ws.data_tick() && shown("first = 1") && !shown("second = 2"),
        "多控制台：切换控制台后变量面板刷新为该控制台快照");
  check(click_in_header("IPython 2", true), "多控制台：切回第二个控制台");
  check(ws.data_tick() && shown("second = 2") && !shown("first = 1"),
        "多控制台：切回后显示第二个控制台快照");

  check(click_in_header("IPython 2", true, true), "多控制台：双击标签重命名");
  check(shown("重命名控制台"), "多控制台：双击标签弹出重命名输入框");
  ws.text("因子分析");
  ui::KeyEvent enter;
  enter.key = ui::Key::Enter;
  ws.key(enter);
  check(ws.ipython_console_title(1) == "因子分析" && shown("因子分析"),
        "多控制台：重命名后标签显示新名称");

  {
    PositionPainter p;
    ws.draw(p);
    const ui::Rect hr = header_rect();
    std::vector<std::pair<double, double>> closes;
    for (const auto& e : p.entries) {
      if (e.text != "×") continue;
      const double cy = e.baseline - p.ascent() + p.line_height() / 2;
      if (cy < hr.y || cy >= hr.bottom()) continue;
      if (e.x + 2 > ws.ipython_dock_rect().x + ws.ipython_dock_rect().w * 0.6) continue;
      closes.emplace_back(e.x + 2, cy);
    }
    std::sort(closes.begin(), closes.end());
    check(closes.size() >= 2, "多控制台：每个标签带关闭按钮");
    if (closes.size() >= 2) {
      ws.mouse_down(closes[1].first, closes[1].second, false);
      ws.mouse_up(closes[1].first, closes[1].second);
    }
  }
  check(ws.ipython_console_count() == 1 && ws.active_ipython_index() == 0 &&
            ws.ipython_console_title(0) == "IPython" && ws.ipython_shell_id() == sid0,
        "多控制台：关闭标签后切换到剩余控制台");

  {
    PositionPainter p;
    ws.draw(p);
    const ui::Rect hr = header_rect();
    std::pair<double, double> close{-1, -1};
    for (const auto& e : p.entries) {
      if (e.text != "×") continue;
      const double cy = e.baseline - p.ascent() + p.line_height() / 2;
      if (cy < hr.y || cy >= hr.bottom()) continue;
      if (e.x + 2 > ws.ipython_dock_rect().x + ws.ipython_dock_rect().w * 0.6) continue;
      close = {e.x + 2, cy};
      break;
    }
    if (close.first >= 0) {
      ws.mouse_down(close.first, close.second, false);
      ws.mouse_up(close.first, close.second);
    }
  }
  check(ws.ipython_console_count() == 0 && !ws.ipython_panel_visible() &&
            ws.ipython_bridge_dir().empty(),
        "多控制台：关闭最后一个控制台后收起面板");

  ws.key(toggle);
  check(ws.ipython_panel_visible() && ws.ipython_console_count() == 1 &&
            ws.ipython_bridge_dir() == base_bridge,
        "数据面板：重新打开面板创建新的默认控制台");
  std::string dir_re;
  std::string cmd_re;
  check(ws.ipython_wants_start(dir_re, cmd_re), "数据面板：重开面板重新请求启动");
  ws.ipython_set_running(true);

  const fs::path fig1 = b1 / "figures" / "fig_0001.png";
  const fs::path fig2 = b1 / "figures" / "fig_0002.png";
  check(make_png(fig1, 0.2, 0.5, 0.8) && make_png(fig2, 0.8, 0.3, 0.2),
        "Plots：生成两张测试图");
  write_file(
      b1 / "snapshot.json",
      R"J({"version":1,"vars":[
    {"name":"alpha","type":"int","shape":"","summary":"value = 42","preview":""},
    {"name":"df","type":"DataFrame","shape":"(2, 2)","summary":"df summary","preview":"",
     "table":{"columns":["a","b"],"index":["0","1"],"rows":[["1","中文"],["2","4"]],"truncated":false}},
    {"name":"beta","type":"float","shape":"","summary":"beta = 3.5","preview":""}
  ],"figures":[{"file":"figures/fig_0001.png"},{"file":"figures/fig_0002.png"}],"error":""})J");
  check(ws.data_tick(), "数据面板：加载含表格与两张图的快照");
  check(shown("变量 (3)") && shown("图 (2)") && shown("Name") && shown("Type") &&
            shown("Size") && shown("alpha") && shown("df") && shown("beta") &&
            shown("DataFrame") && shown("(2, 2)") && shown("value = 42") &&
            shown("fig_0001.png"),
        "数据面板：变量表列头与变量/图条目全部绘制");

  check(click_in_data("过滤变量", false), "变量过滤：点击过滤框聚焦");
  check(ws.focus_area() == ui::Workspace::FocusArea::DataSearch,
        "变量过滤：点击后焦点进入过滤输入框");
  ws.text("df");
  check(shown("df") && shown("DataFrame") && !shown("alpha") && !shown("beta"),
        "变量过滤：按名称/类型/值过滤变量列表");
  {
    ui::KeyEvent bs;
    bs.key = ui::Key::Backspace;
    ws.key(bs);
    ws.key(bs);
    ws.key(bs);
  }
  check(shown("alpha") && shown("beta"), "变量过滤：清空过滤后恢复全部变量");
  ui::KeyEvent esc;
  esc.key = ui::Key::Escape;
  ws.key(esc);
  check(ws.focus_area() != ui::Workspace::FocusArea::DataSearch,
        "变量过滤：Esc 退出过滤输入框");

  check(click_in_data("df", true), "变量浏览器：点击变量名打开预览标签");
  check(shown("变量：df") && shown("类型：DataFrame") && shown("形状：(2, 2)") &&
            shown("Index") && shown("中文") && shown("df  [DataFrame]"),
        "变量浏览器：DataFrame 以结构化表格网格显示");

  check(click_in_data("图 (2)", true), "Plots：点击「图」页签切换");
  check(ws.ipython_data_page() == 1, "Plots：切换到图页");
  check(shown("上张") && shown("下张") && shown("缩小") && shown("放大") && shown("适应") &&
            shown("保存") && shown("全存") && shown("复制") && shown("清除") &&
            shown("1/2") && shown("fig_0001.png") && shown("100%"),
        "Plots：工具条、当前图信息与缩放百分比绘制");
  {
    ImageCountingPainter p;
    ws.draw(p);
    check(p.images >= 1, "Plots：图页预览绘制当前 PNG");
  }
  check(click_in_data("下张", true), "Plots：点击下一张");
  check(ws.ipython_plot_index() == 1 && shown("2/2") && shown("fig_0002.png"),
        "Plots：下一张切换并刷新图与信息");
  check(click_in_data("上张", true) && ws.ipython_plot_index() == 0,
        "Plots：上一张切回");
  check(click_in_data("放大", true) && shown("125%"), "Plots：放大更新缩放百分比");
  check(click_in_data("适应", true) && shown("100%"), "Plots：适应窗口恢复 100%");

  const fs::path out_dir = root / "ipy-spyder-save";
  fs::create_directories(out_dir, ec);
  std::string asked_name;
  ws.pick_save_file = [&](const std::string& name) {
    asked_name = name;
    return (out_dir / ("saved_" + name)).string();
  };
  check(click_in_data("保存", true) && asked_name == "fig_0001.png" &&
            fs::exists(out_dir / "saved_fig_0001.png") &&
            read_file(out_dir / "saved_fig_0001.png") == read_file(fig1),
        "Plots：保存当前图写出 PNG 文件");

  const fs::path all_dir = root / "ipy-spyder-save-all";
  fs::create_directories(all_dir, ec);
  ws.pick_folder = [&](const std::string&) { return all_dir.string(); };
  check(click_in_data("全存", true) && fs::exists(all_dir / "fig_0001.png") &&
            fs::exists(all_dir / "fig_0002.png") &&
            read_file(all_dir / "fig_0002.png") == read_file(fig2),
        "Plots：保存全部写出全部图");

  check(click_in_data("复制", true) && !clip.image.empty() && clip.image == read_file(fig1),
        "Plots：复制当前图 PNG 到剪贴板");
  check(click_in_data("清除", true), "Plots：点击清除");
  check(ws.ipython_data_snapshot().figures.empty() && !fs::exists(fig1) && !fs::exists(fig2) &&
            shown("还没有图"),
        "Plots：清除删除图文件并清空图集");
}

void test_ipython_dock_layout_and_focus(const fs::path& root) {
  const fs::path project = root / "ipython-dock-layout";
  const fs::path script = project / "main.py";
  write_file(script, "value = 1\nprint('HELLO')\n");
  PositionPainter base;
  ui::Workspace ws(ui::resolve_theme("Solarized Light"));
  MemoryClipboard clip;
  clip.value = "KEEP_CLIP";
  ws.set_clipboard(&clip);
  ws.set_metrics(base.advance(), 16.0, base.line_height(), base.ascent());
  ws.resize(1280, 860);
  ws.tool_checker = [](const std::string& cmd) {
    return cmd.find(" -m IPython") != std::string::npos;
  };
  ws.open_folder(core::from_path(project));
  ws.open_path(core::from_path(script));
  const double width_before = ws.editor_content_width();
  check(!ws.ipython_panel_visible() && ws.ipython_dock_rect().empty() &&
            ws.ipython_shell_id() == 0 && !ws.ipython_running(),
        "右侧 IPython 面板：默认隐藏且不创建控制台 shell");
  {
    PositionPainter p;
    ws.draw(p);
    check(!painter_has_text(p, "IPython 数据") && !painter_has_text(p, "重启"),
          "右侧 IPython 面板：隐藏时不绘制数据面板与控制台标题栏");
  }

  ui::KeyEvent toggle;
  toggle.ctrl = true;
  toggle.shift = true;
  toggle.code = 'x';
  ws.key(toggle);
  const ui::Rect dock = ws.ipython_dock_rect();
  check(ws.ipython_panel_visible() && !dock.empty() &&
            ws.focus_area() == ui::Workspace::FocusArea::Ipython && ws.ipython_focused(),
        "右侧 IPython 面板：Ctrl+Shift+X 打开并聚焦控制台");
  check(dock.right() == 1280 && std::abs(dock.w - 380.0) <= 0.51 && dock.y >= 30 &&
            dock.bottom() <= 860,
        "右侧 IPython 面板：位于窗口右侧默认宽 380 且不遮菜单栏/状态栏");
  check(std::abs(ws.editor_content_width() - (width_before - dock.w)) <= 0.51 &&
            ws.editor_content_width() > 0,
        "右侧 IPython 面板：编辑区内容宽度相应缩减");
  check(ws.term_tab_count() == 1 && ws.ipython_shell_id() > 0 &&
            !ws.ipython_running(),
        "右侧 IPython 面板：专用控制台不占用底部终端标签栏");
  const int shell_id = ws.ipython_shell_id();
  std::string start_dir;
  std::string launch;
  check(ws.ipython_wants_start(start_dir, launch) && fs::path(start_dir) == project &&
            ws.ipython_cols() > 10 && ws.ipython_rows() > 2,
        "右侧 IPython 面板：shell 启动目录为工作区根且上报有效 PTY 尺寸");
  ws.ipython_set_running(true);
  check(launch.find("-m IPython") != std::string::npos &&
            launch.find("PYTHONIOENCODING=") != std::string::npos &&
            launch.find("IPYTHONDIR=") != std::string::npos &&
            launch.find("QUANTA_BRIDGE_DIR=") != std::string::npos &&
            launch.find(core::shell::env_prefix("MPLBACKEND", "Agg")) != std::string::npos &&
            launch.find("--no-banner") != std::string::npos &&
            launch.find("--no-confirm-exit") != std::string::npos &&
            (launch.find("--simple-prompt") != std::string::npos) == kIpythonSimplePrompt,
        "右侧 IPython 面板：启动命令重用项目解释器与桥接/IPython 参数");
  std::string stdin_echo_check;
  check(!ws.ipython_take_input(stdin_echo_check) || stdin_echo_check.empty(),
        "右侧 IPython 面板：启动命令走 PTY 进程参数而非写入终端输入造成长串回显");
  {
    PositionPainter p;
    ws.draw(p);
    const ui::Rect dr = ws.ipython_data_rect();
    const ui::Rect cr = ws.ipython_console_rect();
    check(painter_has_text(p, "IPython 数据") && painter_has_text(p, "在 IPython 中运行代码后") &&
              painter_has_text(p, "重启") && painter_has_text(p, "清空") &&
              painter_has_text(p, "×"),
          "右侧 IPython 面板：绘制数据空状态、IPython 标题与重启/清空/关闭按钮");
    bool exact_title = false;
    for (const auto& e : p.entries)
      if (e.text == "IPython" && e.x >= dock.x && e.x < dock.right()) exact_title = true;
    check(exact_title && !dr.empty() && !cr.empty() && dr.y < cr.y &&
              dr.bottom() <= cr.y && std::abs(dr.h - std::floor(dock.h * 0.42)) <= 1.0,
          "右侧 IPython 面板：上半 DataPanel 约 42%、下半控制台约 58%");
    (void)cr;
  }

  // 点击控制台后输入/按键进入专用终端，不落到编辑器。
  const ui::Rect console = ws.ipython_console_rect();
  ws.mouse_down(console.x + 60, console.y + 36, false);
  ws.mouse_up(console.x + 60, console.y + 36);
  check(ws.focus_area() == ui::Workspace::FocusArea::Ipython, "右侧 IPython 面板：点击控制台聚焦");
  ws.text("x = 1");
  std::string typed;
  check(ws.ipython_take_input(typed) && typed == "x = 1" && !ws.dirty(),
        "右侧 IPython 面板：控制台文本输入进入专用终端而不改编辑器");
  ui::KeyEvent enter;
  enter.key = ui::Key::Enter;
  ws.key(enter);
  std::string keyed;
  check(ws.ipython_take_input(keyed) && keyed.find_first_of("\r\n") != std::string::npos,
        "右侧 IPython 面板：控制台按键发送到专用终端");
  ui::KeyEvent shift_enter;
  shift_enter.key = ui::Key::Enter;
  shift_enter.shift = true;
  ws.key(shift_enter);
  std::string keyed_shift;
  check(ws.ipython_take_input(keyed_shift) &&
            keyed_shift.find_first_of("\r\n") != std::string::npos,
        "右侧 IPython 面板：Shift+Enter 在控制台执行当前命令");
  // 点击编辑器后按键回到编辑器。
  ws.mouse_down(500, 300, false);
  ws.mouse_up(500, 300);
  ws.text("Y");
  check(ws.focus_area() == ui::Workspace::FocusArea::Editor && ws.dirty(),
        "右侧 IPython 面板：点击编辑器后输入回到编辑器");
  std::string no_leak;
  check(!ws.ipython_take_input(no_leak) || no_leak.find('Y') == std::string::npos,
        "右侧 IPython 面板：编辑器输入不串进右侧控制台");
  // Esc 从控制台回到编辑器，之后的编辑快捷键不泄漏。
  ws.mouse_down(console.x + 60, console.y + 36, false);
  ws.mouse_up(console.x + 60, console.y + 36);
  ws.text("Z");
  ws.ipython_take_input(no_leak);
  ui::KeyEvent esc;
  esc.key = ui::Key::Escape;
  ws.key(esc);
  check(ws.focus_area() == ui::Workspace::FocusArea::Editor,
        "右侧 IPython 面板：Esc 从控制台回到编辑器");
  ws.text("Q");
  std::string after_esc;
  check(!ws.ipython_take_input(after_esc) || after_esc.find('Q') == std::string::npos,
        "右侧 IPython 面板：Esc 后的输入进入编辑器");

  // 底部终端仍独立：Ctrl+` 打开底部终端，输入不互串。
  ui::KeyEvent term_key;
  term_key.ctrl = true;
  term_key.code = '`';
  ws.key(term_key);
  check(ws.term_tab_count() == 1 && ws.focus_area() == ui::Workspace::FocusArea::Terminal &&
            ws.ipython_panel_visible(),
        "右侧 IPython 面板：Ctrl+` 仍打开底部终端且不关闭右侧面板");
  ws.text("bottom");
  std::string bottom_in;
  std::string ipy_in;
  check(ws.term_take_input(0, bottom_in) && bottom_in == "bottom" &&
            (!ws.ipython_take_input(ipy_in) || ipy_in.find("bottom") == std::string::npos),
        "右侧 IPython 面板：底部终端输入不串到右侧控制台");
  ws.key(term_key);  // 关闭底部终端，焦点回编辑器
  check(!ws.term_focused() && ws.focus_area() == ui::Workspace::FocusArea::Editor,
        "右侧 IPython 面板：Ctrl+` 关闭底部终端后焦点回编辑器");

  ws.key(toggle);
  check(!ws.ipython_panel_visible() && ws.ipython_dock_rect().empty() &&
            std::abs(ws.editor_content_width() - width_before) <= 0.51,
        "右侧 IPython 面板：关闭面板恢复编辑区宽度");
  check(ws.ipython_running() && ws.ipython_shell_id() == shell_id,
        "右侧 IPython 面板：关闭面板只隐藏不杀控制台进程");

  const auto click_text = [&](ui::Workspace& target, const std::string& label, bool exact,
                              double min_x = 0.0, double max_x = 4000.0,
                              bool right = false) {
    PositionPainter p;
    target.draw(p);
    for (auto it = p.entries.rbegin(); it != p.entries.rend(); ++it) {
      const bool match = exact ? it->text == label : it->text.find(label) != std::string::npos;
      if (!match || it->x < min_x || it->x > max_x) continue;
      const double cy = it->baseline - p.ascent() + p.line_height() / 2;
      if (right) {
        target.right_click(it->x + 2, cy);
      } else {
        target.mouse_down(it->x + 2, cy, false);
        target.mouse_up(it->x + 2, cy);
      }
      return true;
    }
    return false;
  };
  // 活动栏第 5 图标重新打开，复用同一会话。
  check(click_python_activity(ws) && ws.ipython_panel_visible() &&
            ws.focus_area() == ui::Workspace::FocusArea::Ipython,
        "右侧 IPython 面板：活动栏第 5 图标打开并聚焦控制台");
  check(ws.ipython_shell_id() == shell_id && ws.ipython_running() &&
            !ws.ipython_wants_start(start_dir),
        "右侧 IPython 面板：再次打开复用同一控制台会话而不重启");
  std::string reuse_in;
  check(!ws.ipython_take_input(reuse_in) || reuse_in.find("-m IPython") == std::string::npos,
        "右侧 IPython 面板：复用会话不重新注入启动命令");
  // 标题栏关闭按钮。
  check(click_text(ws, "×", true, dock.x, dock.right()) && !ws.ipython_panel_visible() &&
            ws.focus_area() == ui::Workspace::FocusArea::Editor,
        "右侧 IPython 面板：标题栏关闭按钮隐藏面板并归还焦点");
  // 视图菜单。
  check(click_text(ws, "视图", true, 0.0, 2000.0) &&
            click_text(ws, "IPython 面板", true, 0.0, 2000.0) &&
            ws.ipython_panel_visible() &&
            ws.focus_area() == ui::Workspace::FocusArea::Ipython,
        "右侧 IPython 面板：视图菜单 IPython 面板入口打开");
  ui::KeyEvent f6;
  f6.key = ui::Key::F6;
  ws.key(f6);
  check(ws.focus_area() == ui::Workspace::FocusArea::Editor,
        "右侧 IPython 面板：F6 从控制台切回编辑器");
  ws.key(f6);
  check(ws.focus_area() == ui::Workspace::FocusArea::Sidebar,
        "右侧 IPython 面板：F6 焦点循环进入侧边栏");
  ws.key(f6);
  check(ws.focus_area() == ui::Workspace::FocusArea::Ipython,
        "右侧 IPython 面板：F6 焦点循环进入右侧控制台");
  const double editor_scroll_before = ws.active_scroll_pos();
  ws.scroll_at(console.x + 40, console.y + 30, 3);
  ws.scroll_at(dock.x + 50, dock.y + 40, 2);
  check(ws.active_scroll_pos() == editor_scroll_before,
        "右侧 IPython 面板：dock 内滚轮不滚动编辑器");

  // 右键菜单：清空/重启/关闭。
  ws.ipython_feed("\x1b[2J\x1b[H" "HELLO_DOCK\r\n");
  {
    PositionPainter p;
    ws.draw(p);
    check(painter_has_text(p, "HELLO_DOCK"), "右侧 IPython 面板：控制台绘制 shell 输出");
  }
  ws.right_click(console.x + 80, console.y + 40);
  check(click_text(ws, "清空控制台", true) && ws.ipython_running() &&
            ws.ipython_shell_id() == shell_id,
        "右侧 IPython 面板：右键菜单清空控制台但不杀进程");
  {
    PositionPainter p;
    ws.draw(p);
    check(!painter_has_text(p, "HELLO_DOCK"),
          "右侧 IPython 面板：清空控制台只清屏");
  }
  ws.ipython_feed("STILL_RUNNING\r\n");
  ws.right_click(console.x + 80, console.y + 40);
  std::string restart_launch;
  check(click_text(ws, "重启 IPython（清空变量）", true) &&
            ws.ipython_shell_id() == shell_id && !ws.ipython_running() &&
            ws.ipython_wants_start(start_dir, restart_launch),
        "右侧 IPython 面板：右键菜单重启复用同一 shell id 并重新排队启动");
  {
    PositionPainter p;
    ws.draw(p);
    check(!painter_has_text(p, "STILL_RUNNING"),
          "右侧 IPython 面板：重启清空旧控制台屏幕");
    std::string restart_in;
    check(restart_launch.find("-m IPython") != std::string::npos &&
              (!ws.ipython_take_input(restart_in) || restart_in.find("STILL_RUNNING") == std::string::npos),
          "右侧 IPython 面板：重启丢弃旧 outbox 只更新启动命令");
  }
  ws.ipython_set_running(true);
  ws.ipython_feed("AFTER_RESTART\r\n");
  ws.right_click(console.x + 80, console.y + 40);
  check(click_text(ws, "关闭面板", true) && !ws.ipython_panel_visible(),
        "右侧 IPython 面板：右键菜单关闭面板");

  // 标题栏重启/清空/关闭按钮。
  ws.key(toggle);
  check(ws.ipython_panel_visible() && ws.focus_area() == ui::Workspace::FocusArea::Ipython,
        "右侧 IPython 面板：Ctrl+Shift+X 重新打开");
  ws.ipython_feed("HEADER_CLEAR\r\n");
  check(click_text(ws, "清空", true, dock.x, dock.right()) && ws.ipython_running() &&
            ws.ipython_shell_id() == shell_id,
        "右侧 IPython 面板：标题栏清空按钮");
  {
    PositionPainter p;
    ws.draw(p);
    check(!painter_has_text(p, "HEADER_CLEAR"),
          "右侧 IPython 面板：标题栏清空按钮清掉屏幕");
  }
  ws.ipython_feed("HEADER_RESTART\r\n");
  check(click_text(ws, "重启", true, dock.x, dock.right()) &&
            ws.ipython_shell_id() == shell_id && !ws.ipython_running() &&
            ws.ipython_wants_start(start_dir),
        "右侧 IPython 面板：标题栏重启按钮");
  ws.ipython_set_running(true);
  ws.ipython_take_input(reuse_in);

  // 变量数据面板可关闭隐藏，控制台占满整个 dock；点控制台标题栏「数据」可恢复。
  {
    const ui::Rect dr = ws.ipython_data_rect();
    const ui::Rect full_dock = ws.ipython_dock_rect();
    const ui::Rect cons = ws.ipython_console_rect();
    check(!dr.empty() && cons.bottom() <= full_dock.bottom() + 0.5,
          "右侧 IPython 面板：数据面板默认位于 dock 上半部");
    ws.mouse_down(dr.right() - 14.0, dr.y + 16.0, false);
    ws.mouse_up(dr.right() - 14.0, dr.y + 16.0);
    PositionPainter hidden;
    ws.draw(hidden);
    check(ws.ipython_data_rect().empty() &&
              ws.ipython_console_rect().y <= full_dock.y + 40.0 &&
              ws.ipython_console_rect().bottom() >= full_dock.bottom() - 1.0 &&
              !painter_has_text(hidden, "IPython 数据"),
          "右侧 IPython 面板：点数据面板关闭按钮隐藏上半部，控制台占满 dock");
    PositionPainter hm;
    PositionPainter::Entry data_btn;
    ws.draw(hm);
    for (const auto& e : hm.entries)
      if (e.text == "数据" && e.x >= full_dock.x && e.x + 40 <= full_dock.right()) data_btn = e;
    check(!data_btn.text.empty(), "数据面板隐藏后控制台标题栏显示「数据」恢复按钮");
    if (!data_btn.text.empty()) {
      ws.mouse_down(data_btn.x + 2.0, data_btn.baseline - 5.0, false);
      ws.mouse_up(data_btn.x + 2.0, data_btn.baseline - 5.0);
    }
    PositionPainter restored;
    ws.draw(restored);
    check(!ws.ipython_data_rect().empty() && painter_has_text(restored, "IPython 数据") &&
              std::abs(ws.ipython_data_rect().h - std::floor(full_dock.h * 0.42)) <= 1.0 &&
              ws.ipython_console_rect().bottom() <= full_dock.bottom() + 0.5,
          "点控制台「数据」按钮恢复上半部变量面板");
  }

  check(click_text(ws, "×", true, dock.x, dock.right()) && !ws.ipython_panel_visible(),
        "右侧 IPython 面板：标题栏关闭按钮");

  // 分隔线拖拽改宽度并 clamp 在 280..（给编辑器留 200px，上限 1100）。
  ws.key(toggle);
  const ui::Rect d0 = ws.ipython_dock_rect();
  ws.mouse_down(d0.x, d0.y + 80, false);
  ws.mouse_move(800, d0.y + 80);
  ws.mouse_up(800, d0.y + 80);
  check(std::abs(ws.ipython_dock_rect().w - 480.0) <= 1.0,
        "右侧 IPython 面板：拖拽分隔线调整宽度");
  ws.mouse_down(ws.ipython_dock_rect().x, d0.y + 80, false);
  ws.mouse_move(100, d0.y + 80);
  ws.mouse_up(100, d0.y + 80);
  check(ws.ipython_dock_rect().w > 600.0 && ws.editor_content_width() >= 199.0 &&
            std::abs(ws.ipython_dock_rect().w - 792.0) <= 1.0,
        "右侧 IPython 面板：拖拽最大宽度可超过 600 且给编辑器保留 200px");
  ws.mouse_down(ws.ipython_dock_rect().x, d0.y + 80, false);
  ws.mouse_move(1200, d0.y + 80);
  ws.mouse_up(1200, d0.y + 80);
  check(std::abs(ws.ipython_dock_rect().w - 280.0) <= 0.51,
        "右侧 IPython 面板：拖拽最小宽度 clamp 280");
  // 窄窗口下不崩溃。
  ws.resize(300, 300);
  {
    PositionPainter tiny;
    ws.draw(tiny);
  }
  check(true, "右侧 IPython 面板：resize 300x300 后绘制不崩溃");
  ws.resize(1280, 860);
  {
    PositionPainter restored;
    ws.draw(restored);
  }

  // 与面板/侧边栏停靠右侧互斥。
  {
    ui::Workspace w2(ui::Theme{});
    w2.set_metrics(base.advance(), 16.0, base.line_height(), base.ascent());
    w2.resize(1280, 860);
    w2.tool_checker = ws.tool_checker;
    w2.open_folder(core::from_path(project));
    w2.open_path(core::from_path(script));
    w2.key(term_key);
    ui::KeyEvent panel_right;
    panel_right.ctrl = true;
    panel_right.alt = true;
    panel_right.code = 'p';
    w2.key(panel_right);
    check(w2.panel_docked_right(), "右侧 IPython 面板：切换面板停靠右侧前置");
    check(click_python_activity(w2) && w2.ipython_panel_visible() &&
              !w2.panel_docked_right(),
          "右侧 IPython 面板：打开 dock 自动取消面板停靠右侧避免冲突");
    w2.set_focus(ui::Workspace::FocusArea::Editor);
    ui::KeyEvent side_right;
    side_right.ctrl = true;
    side_right.alt = true;
    side_right.code = 's';
    w2.key(side_right);
    check(!w2.ipython_panel_visible() && w2.sidebar_docked_right(),
          "右侧 IPython 面板：启用侧边栏停靠右侧会关闭冲突 dock");
    w2.key(toggle);
    check(w2.ipython_panel_visible() && !w2.sidebar_docked_right(),
          "右侧 IPython 面板：侧边栏停靠右侧时打开 dock 自动取消其右侧停靠");
  }
}

void test_ipython_dock_launch_and_runtime(const fs::path& root) {
  const fs::path project = root / "ipy-dock-runtime";
  const fs::path script = project / core::to_path("ipy 运行.py");
  write_file(script, "alpha = 42\nprint('RUN_OK', alpha)\n");
  const fs::path fake_python =
      project / core::to_path("假 环境") / core::to_path("python 3");
  write_file(fake_python, "placeholder\n");
  const std::string fake_python_utf8 = core::from_path(fake_python);
  core::Json settings = core::Json::object();
  settings.set("python.defaultInterpreterPath", core::Json(fake_python_utf8));
  write_file(project / ".vscode" / "settings.json", settings.dump());
  const std::string quoted_python = core::shell::quote(fake_python_utf8);
  const std::string abs_script =
      core::from_path(fs::absolute(script).lexically_normal());
  const auto magic_quoted = [](const std::string& path) {
    std::string out;
    for (char c : path) {
      if (c == '\\' || c == '"') out.push_back('\\');
      out.push_back(c);
    }
    return out;
  };
  const std::string quoted_script = "\"" + magic_quoted(abs_script) + "\"";

  PositionPainter painter;
  ui::Workspace ws(ui::Theme{});
  ws.set_metrics(painter.advance(), 16.0, painter.line_height(), painter.ascent());
  ws.resize(1280, 860);
  std::vector<std::string> probes;
  ws.tool_checker = [&](const std::string& cmd) {
    probes.push_back(cmd);
    return cmd.find("假 环境") != std::string::npos &&
           cmd.find("-m IPython") != std::string::npos;
  };
  ws.open_folder(core::from_path(project));
  ws.open_path(core::from_path(script));
  ws.set_focus(ui::Workspace::FocusArea::Editor);
  ws.text("# dirty\n");
  check(ws.dirty(), "IPython 右控制台：测试前置脚本已修改但未保存");

  const int base_terms = ws.term_tab_count();
  ws.run_file_in_ipython();
  check(ws.ipython_panel_visible() && ws.term_tab_count() == base_terms,
        "IPython 右控制台：运行当前文件打开右侧 dock 且不新建底部终端标签");
  check(!ws.ipython_focused() && ws.focus_area() == ui::Workspace::FocusArea::Editor,
        "IPython 右控制台：运行当前文件不抢走编辑器焦点");
  check(read_file(script).find("# dirty") == 0,
        "IPython 右控制台：运行当前文件前先保存脏文档");
  const int ipy_id = ws.ipython_shell_id();
  std::string ipy_dir;
  std::string launch_line;
  check(ipy_id > 0 && ws.ipython_wants_start(ipy_dir, launch_line) && fs::path(ipy_dir) == project,
        "IPython 右控制台：请求平台按工作区根启动专用 shell");
  ws.ipython_set_running(true);
  std::string payload_line;
  check(ws.ipython_take_input(payload_line) && !payload_line.empty(),
        "IPython 右控制台：%run payload 进入专用终端输入队列");
#ifdef _WIN32
  check(launch_line.find(" & exit") != std::string::npos,
        "IPython 右控制台：Windows 启动命令以 & exit 跟随控制台退出");
#else
  check(launch_line.find("exec ") != std::string::npos,
        "IPython 右控制台：POSIX 启动命令用 exec 顶替 shell");
#endif
  check(launch_line.find(quoted_python) != std::string::npos &&
            launch_line.find("-m IPython") != std::string::npos,
        "IPython 右控制台：含空格/中文路径的项目解释器被正确引用并优先 -m IPython");
  check(launch_line.find("PYTHONIOENCODING=") != std::string::npos &&
            launch_line.find("IPYTHONDIR=") != std::string::npos &&
            launch_line.find("QUANTA_BRIDGE_DIR=") != std::string::npos &&
            launch_line.find(core::shell::env_prefix("MPLBACKEND", "Agg")) != std::string::npos &&
            launch_line.find("MPLCONFIGDIR=") != std::string::npos,
        "IPython 右控制台：启动注入 UTF-8/桥接/MPL 环境变量");
  check(launch_line.find("--no-banner") != std::string::npos &&
            launch_line.find("--no-confirm-exit") != std::string::npos &&
            (launch_line.find("--simple-prompt") != std::string::npos) == kIpythonSimplePrompt,
        "IPython 右控制台：附加 --no-banner/--no-confirm-exit，Windows 本地用 --simple-prompt 支持行内图");
  check(payload_line.find("%run -i \"") == 0 &&
            payload_line.find(quoted_script) != std::string::npos,
        "IPython 右控制台：运行当前文件生成正确引用的 %run -i 绝对路径");
  check(!probes.empty() && probes.front().find("假 环境") != std::string::npos &&
            probes.front().find("-m IPython") != std::string::npos,
        "IPython 右控制台：探测项目解释器时使用 -m IPython");
  const std::string expected_bridge =
      core::ipython_bridge_dir(core::from_path(project));
  const fs::path startup_script =
      core::to_path(core::cache_dir()) / "ipython" / "profile_default" / "startup" /
      "00_quanta_bridge.py";
  const fs::path bridge_path = core::to_path(ws.ipython_bridge_dir());
  check(ws.ipython_bridge_dir() == expected_bridge && fs::exists(startup_script),
        "IPython 右控制台：写出桥接启动脚本并记录桥接目录");

  // 单行发送：原样进入右侧控制台，保持编辑器焦点。
  ws.mouse_down(500, 300, false);
  ws.mouse_up(500, 300);
  goto_line(ws, 2);
  ui::KeyEvent send;
  send.ctrl = true;
  send.alt = true;
  send.key = ui::Key::Enter;
  ws.key(send);
  std::string single;
  check(ws.ipython_take_input(single) &&
            single == (kIpythonSimplePrompt ? "alpha = 42\r" : "alpha = 42\n") &&
            !ws.ipython_focused() && ws.term_tab_count() == base_terms,
        "IPython 右控制台：Ctrl+Alt+Enter 单行发送到右侧控制台且保持编辑器焦点");
  // 默认 Shift+Enter 在 Python 编辑器里发送当前行到 IPython。
  goto_line(ws, 2);
  ui::KeyEvent shift_send;
  shift_send.key = ui::Key::Enter;
  shift_send.shift = true;
  ws.key(shift_send);
  std::string single_shift;
  check(ws.ipython_take_input(single_shift) &&
            single_shift == (kIpythonSimplePrompt ? "alpha = 42\r" : "alpha = 42\n") &&
            !ws.ipython_focused() && ws.term_tab_count() == base_terms,
        "IPython 右控制台：Shift+Enter 默认发送当前行到 IPython 且保持编辑器焦点");
  // 多行选区通过 exec 发送。
  ui::KeyEvent all;
  all.ctrl = true;
  all.code = 'a';
  ws.key(all);
  ws.key(send);
  std::string multi;
  check(ws.ipython_take_input(multi) && multi.rfind("exec(\"", 0) == 0 &&
            multi.find("alpha = 42") != std::string::npos &&
            multi.find("\\n") != std::string::npos,
        "IPython 右控制台：多行选区通过 exec 保留缩进换行");

  // 编辑区右键 .py：无选区运行当前文件，有选区运行选中代码。
  {
    const auto click_ctx_item = [&](const std::string& label) {
      PositionPainter mp;
      ws.draw(mp);
      for (const auto& e : mp.entries) {
        if (e.text != label) continue;
        const double cy = e.baseline - mp.ascent() + mp.line_height() / 2;
        ws.mouse_down(e.x + 2, cy, false);
        ws.mouse_up(e.x + 2, cy);
        return true;
      }
      return false;
    };
    ws.mouse_down(500, 300, false);
    ws.mouse_up(500, 300);
    ws.right_click(500, 300);
    PositionPainter file_menu;
    ws.draw(file_menu);
    check(painter_has_exact(file_menu, "在 IPython 中运行当前文件"),
          "Python 编辑器右键无选区显示在 IPython 中运行当前文件");
    check(click_ctx_item("在 IPython 中运行当前文件"), "点击右键菜单运行当前文件");
    std::string runfile;
    check(ws.ipython_take_input(runfile) && runfile.rfind("%run -i \"", 0) == 0 &&
              runfile.find(quoted_script) != std::string::npos,
          "右键在 IPython 中运行当前文件发送 %run -i");
    ui::KeyEvent select_all;
    select_all.ctrl = true;
    select_all.code = 'a';
    ws.key(select_all);
    ws.right_click(500, 300);
    PositionPainter selection_menu;
    ws.draw(selection_menu);
    check(painter_has_exact(selection_menu, "在 IPython 中运行选中代码") &&
              !painter_has_exact(selection_menu, "在 IPython 中运行当前文件"),
          "Python 编辑器右键有选区显示在 IPython 中运行选中代码且保留选区");
    check(click_ctx_item("在 IPython 中运行选中代码"), "点击右键菜单运行选中代码");
    std::string runsel;
    check(ws.ipython_take_input(runsel) && runsel.rfind("exec(\"", 0) == 0 &&
              runsel.find("alpha = 42") != std::string::npos,
          "右键在 IPython 中运行选中代码发送 exec 选区");
  }

  // 旧 shell 退出前 outbox 还留着输入；退出后再次发送必须重启同 id 并丢弃旧输入。
  ws.mouse_down(500, 300, false);
  ws.mouse_up(500, 300);
  goto_line(ws, 2);
  write_file(bridge_path / "snapshot.json",
             R"({"version":1,"vars":[],"figures":[],"error":"old"})");
  write_file(bridge_path / "figures" / "fig_0001.png", "old");
  ws.set_focus(ui::Workspace::FocusArea::Ipython);
  ws.text("stale_before_recovery");
  ws.set_focus(ui::Workspace::FocusArea::Editor);
  ws.ipython_set_running(false);
  ws.send_to_repl();
  check(ws.ipython_shell_id() == ipy_id && ws.term_tab_count() == base_terms &&
            ws.ipython_panel_visible() && !ws.ipython_focused(),
        "IPython 右控制台：控制台退出后再次发送复用同一控制台且不新建标签");
  std::string restart_cmd1;
  check(ws.ipython_wants_start(ipy_dir, restart_cmd1),
        "IPython 右控制台：死控制台再次发送会重新请求启动 shell");
  ws.ipython_set_running(true);
  std::string restarted;
  check(restart_cmd1.find(quoted_python) != std::string::npos &&
            restart_cmd1.find("-m IPython") != std::string::npos &&
            ws.ipython_take_input(restarted) &&
            restarted.find("alpha = 42") != std::string::npos &&
            restarted.find("stale_before_recovery") == std::string::npos,
        "IPython 右控制台：死控制台重启丢弃旧 outbox 并发送本次代码");
  check(!fs::exists(bridge_path / "snapshot.json") &&
            !fs::exists(bridge_path / "figures" / "fig_0001.png"),
        "IPython 右控制台：重启重新安装桥接并清掉旧 snapshot 与旧图");

  // 死控制台上运行文件：自动重启并送入新的 %run。
  ws.set_focus(ui::Workspace::FocusArea::Ipython);
  ws.text("stale_before_run");
  ws.set_focus(ui::Workspace::FocusArea::Editor);
  ws.ipython_set_running(false);
  ws.run_file_in_ipython();
  check(ws.ipython_shell_id() == ipy_id && ws.term_tab_count() == base_terms &&
            !ws.ipython_focused(),
        "IPython 右控制台：死控制台上运行文件复用同一控制台且不抢焦点");
  std::string restart_cmd2;
  check(ws.ipython_wants_start(ipy_dir, restart_cmd2),
        "IPython 右控制台：死控制台上运行文件重新请求启动 shell");
  ws.ipython_set_running(true);
  std::string rerun;
  check(restart_cmd2.find(quoted_python) != std::string::npos &&
            restart_cmd2.find("-m IPython") != std::string::npos &&
            ws.ipython_take_input(rerun) &&
            rerun.find("%run -i " + quoted_script) != std::string::npos &&
            rerun.find("stale_before_run") == std::string::npos,
        "IPython 右控制台：死控制台运行文件重启后先启动再送入 %run -i");

  // 显式重启：清屏、清数据、同 shell id，不新建底部标签。
  ws.ipython_feed("\x1b[2J\x1b[H" "OLD_SCREEN\r\n");
  write_file(bridge_path / "snapshot.json",
             R"({"version":1,"vars":[{"name":"old","type":"int","summary":"1"}],"figures":[],"error":""})");
  check(ws.data_tick() && ws.ipython_data_snapshot().variables.size() == 1,
        "IPython 右控制台：测试前置写入旧快照");
  ws.restart_ipython();
  std::string relaunch_cmd;
  check(ws.ipython_shell_id() == ipy_id && ws.ipython_panel_visible() &&
            !ws.ipython_running() && ws.ipython_wants_start(ipy_dir, relaunch_cmd),
        "IPython 右控制台：重启 IPython 复用同一 shell id 并重新排队启动");
  check(ws.ipython_data_snapshot().variables.empty(),
        "IPython 右控制台：重启 IPython 清空数据面板变量");
  {
    PositionPainter rp;
    ws.draw(rp);
    check(!painter_has_text(rp, "OLD_SCREEN") && !painter_has_text(rp, "HOLD_SCREEN"),
          "IPython 右控制台：重启清空旧控制台屏幕");
  }
  ws.ipython_set_running(true);
  std::string relaunch;
  check(relaunch_cmd.find("-m IPython") != std::string::npos &&
            (!ws.ipython_take_input(relaunch) || relaunch.find("OLD_SCREEN") == std::string::npos),
        "IPython 右控制台：重启只更新启动命令并清掉旧输入");
  ws.ipython_feed("\x1b[2J\x1b[HCLEAR_TARGET\r\n");
  ws.clear_ipython();
  {
    PositionPainter cp;
    ws.draw(cp);
    check(!painter_has_text(cp, "CLEAR_TARGET") && ws.ipython_running() &&
              ws.ipython_shell_id() == ipy_id,
          "IPython 右控制台：清空控制台只清屏不杀进程");
  }

  {
    ui::Workspace fallback(ui::Theme{});
    fallback.set_metrics(painter.advance(), 16.0, painter.line_height(), painter.ascent());
    fallback.resize(1280, 860);
    fallback.tool_checker = [](const std::string& cmd) {
      return cmd == "ipython3" || cmd == "ipython";
    };
    fallback.open_folder(core::from_path(project));
    fallback.open_path(core::from_path(script));
    fallback.toggle_repl();
    check(fallback.ipython_panel_visible() &&
              fallback.focus_area() == ui::Workspace::FocusArea::Ipython,
          "IPython 右控制台：旧 REPL 入口迁移为打开右侧面板");
    std::string fdir;
    std::string cmd;
    fallback.ipython_wants_start(fdir, cmd);
    fallback.ipython_set_running(true);
    check(cmd.find("-m IPython") == std::string::npos &&
              (cmd.find("ipython3") != std::string::npos ||
               cmd.find("ipython") != std::string::npos) &&
              cmd.find("--no-banner") != std::string::npos,
          "IPython 右控制台：项目解释器缺 IPython 时回退 PATH 上的系统 IPython");
  }
  {
    ui::Workspace plain(ui::Theme{});
    plain.set_metrics(painter.advance(), 16.0, painter.line_height(), painter.ascent());
    plain.resize(1280, 860);
    plain.tool_checker = [](const std::string&) { return false; };
    plain.open_folder(core::from_path(project));
    plain.open_path(core::from_path(script));
    plain.run_file_in_ipython();
    check(plain.ipython_panel_visible() && !plain.ipython_focused(),
          "IPython 右控制台：纯 Python 回退运行文件不抢焦点");
    std::string pdir;
    std::string launch;
    plain.ipython_wants_start(pdir, launch);
    plain.ipython_set_running(true);
    std::string payload;
    plain.ipython_take_input(payload);
    check(plain.ipython_bridge_dir().empty() && !plain.ipython_bridge_active(),
          "IPython 右控制台：纯 Python 回退不安装桥接");
    check(launch.find(quoted_python) != std::string::npos &&
              launch.find(" -i") != std::string::npos &&
              launch.find("PYTHONIOENCODING=") != std::string::npos &&
              launch.find("IPYTHONDIR=") != std::string::npos &&
              launch.find("QUANTA_BRIDGE_DIR=") == std::string::npos &&
              launch.find("MPLBACKEND=") == std::string::npos &&
              launch.find("--no-banner") == std::string::npos &&
              launch.find("--simple-prompt") == std::string::npos &&
              launch.find("--no-confirm-exit") == std::string::npos,
          "IPython 右控制台：没有 IPython 时回退项目解释器 -i 且不附加 IPython 参数");
    check(payload.find("__file__") != std::string::npos &&
              payload.find("sys.path") != std::string::npos &&
              payload.find("%run") == std::string::npos &&
              payload.find(core::from_path(script.filename())) != std::string::npos,
          "IPython 右控制台：纯 Python -i 回退运行文件补齐 __file__ 与 sys.path");
  }

  // 旧 ProcessHost 分支仅在测试注入 set_repl_host 时保留。
  {
    RecordingProcessHost host;
    ui::Workspace plain(ui::Theme{});
    plain.set_repl_host(&host);
    plain.tool_checker = [](const std::string&) { return false; };
    plain.open_folder(core::from_path(project));
    plain.open_path(core::from_path(script));
    plain.toggle_repl();
    check(host.commands.size() == 1 &&
              host.commands.front().find(quoted_python) != std::string::npos &&
              host.commands.front().find(" -i") != std::string::npos &&
              host.commands.front().find("PYTHONIOENCODING=") != std::string::npos &&
              host.commands.front().find("IPYTHONDIR=") != std::string::npos &&
              host.commands.front().find("--no-banner") == std::string::npos &&
              host.commands.front().find("--simple-prompt") == std::string::npos &&
              host.commands.front().find("--no-confirm-exit") == std::string::npos,
          "旧 ProcessHost REPL：没有 IPython 时回退项目解释器 -i");
    plain.run_file_in_ipython();
    check(host.input.find("__file__") != std::string::npos &&
              host.input.find("sys.path") != std::string::npos &&
              host.input.find("%run") == std::string::npos &&
              host.input.find(core::from_path(script.filename())) != std::string::npos,
          "旧 ProcessHost REPL：纯 Python -i 回退运行文件补齐 __file__ 与 sys.path");
  }
  {
    RecordingProcessHost host;
    ui::Workspace real(ui::Theme{});
    real.set_repl_host(&host);
    real.tool_checker = [](const std::string& cmd) {
      return cmd.find("假 环境") != std::string::npos &&
             cmd.find("-m IPython") != std::string::npos;
    };
    real.open_folder(core::from_path(project));
    real.open_path(core::from_path(script));
    real.toggle_repl();
    check(host.commands.size() == 1 &&
              host.commands.front().find(quoted_python) != std::string::npos &&
              host.commands.front().find("-m IPython") != std::string::npos &&
              host.commands.front().find("--simple-prompt") != std::string::npos,
          "旧 ProcessHost REPL：共用项目解释器启动命令并保留 --simple-prompt");
  }
  {
    const fs::path text_file = project / "notes.txt";
    write_file(text_file, "not python\n");
    ui::Workspace reject(ui::Theme{});
    reject.set_metrics(painter.advance(), 16.0, painter.line_height(), painter.ascent());
    reject.resize(1280, 860);
    reject.open_folder(core::from_path(project));
    reject.open_path(core::from_path(text_file));
    reject.set_focus(ui::Workspace::FocusArea::Editor);
    reject.text("dirty");
    const int before = reject.term_tab_count();
    reject.run_file_in_ipython();
    check(reject.term_tab_count() == before && reject.dirty() &&
              !reject.ipython_panel_visible() && reject.ipython_shell_id() == 0,
          "IPython 右控制台：非 .py/.ipy 文件拒绝运行且不打开控制台");
    reject.new_blank();
    const int after_blank = reject.term_tab_count();
    reject.set_focus(ui::Workspace::FocusArea::Editor);
    reject.run_file_in_ipython();
    check(reject.term_tab_count() == after_blank && !reject.ipython_panel_visible(),
          "IPython 右控制台：无磁盘路径的未命名标签拒绝运行");
    reject.show_settings();
    const int after_settings = reject.term_tab_count();
    reject.run_file_in_ipython();
    check(reject.term_tab_count() == after_settings && !reject.ipython_panel_visible(),
          "IPython 右控制台：虚拟标签页拒绝运行");
  }
}

void test_ipython_dock_commands(const fs::path& root) {
  const fs::path project = root / "ipy-dock-commands";
  const fs::path script = project / "main.py";
  write_file(script, "x = 1\n");
  const fs::path keybindings = core::to_path(ui::keybindings_path());
  std::error_code kbec;
  fs::create_directories(keybindings.parent_path(), kbec);
  write_file(keybindings,
             R"({"bindings":{"view.ipython":"ctrl+alt+shift+j","run.restartIpython":"ctrl+alt+shift+k","run.clearIpython":"ctrl+alt+shift+l"}})");
  {
    PositionPainter bp;
    ui::Workspace ws(ui::Theme{});
    ws.set_metrics(bp.advance(), 16.0, bp.line_height(), bp.ascent());
    ws.resize(1280, 860);
    ws.tool_checker = [](const std::string& cmd) {
      return cmd.find(" -m IPython") != std::string::npos;
    };
    ws.open_folder(core::from_path(project));
    ws.open_path(core::from_path(script));
    const auto command_key = [](char code) {
      ui::KeyEvent ev;
      ev.ctrl = true;
      ev.alt = true;
      ev.shift = true;
      ev.code = code;
      return ev;
    };
    ws.key(command_key('j'));
    check(ws.ipython_panel_visible() &&
              ws.focus_area() == ui::Workspace::FocusArea::Ipython,
          "IPython 面板命令：view.ipython 键位打开右侧面板");
    std::string dir;
    std::string relaunch_cmd;
    check(ws.ipython_wants_start(dir), "IPython 面板命令：打开后请求启动 shell");
    ws.ipython_set_running(true);
    std::string launch;
    ws.ipython_take_input(launch);
    const int shell_id = ws.ipython_shell_id();
    ws.ipython_feed("\x1b[2J\x1b[HCMD_CLEAR_MARK\r\n");
    ws.key(command_key('l'));
    {
      PositionPainter p;
      ws.draw(p);
      check(!painter_has_text(p, "CMD_CLEAR_MARK") && ws.ipython_running() &&
                ws.ipython_shell_id() == shell_id && ws.ipython_panel_visible(),
            "IPython 面板命令：run.clearIpython 清屏不清变量进程");
    }
    const fs::path bridge_path = core::to_path(ws.ipython_bridge_dir());
    write_file(bridge_path / "snapshot.json",
               R"({"version":1,"vars":[{"name":"gone","type":"int","summary":"1"}],"figures":[],"error":""})");
    check(ws.data_tick() && ws.ipython_data_snapshot().variables.size() == 1,
          "IPython 面板命令：测试前置快照");
    ws.ipython_feed("\x1b[2J\x1b[HCMD_RESTART_MARK\r\n");
    ws.key(command_key('k'));
    {
      PositionPainter p;
      ws.draw(p);
      check(!painter_has_text(p, "CMD_RESTART_MARK") && !ws.ipython_running() &&
                ws.ipython_shell_id() == shell_id && ws.ipython_wants_start(dir, relaunch_cmd),
            "IPython 面板命令：run.restartIpython 清屏同 id 并重新排队启动");
    }
    check(ws.ipython_data_snapshot().variables.empty() &&
              !fs::exists(bridge_path / "snapshot.json"),
          "IPython 面板命令：重启命令清空数据面板与旧快照");
    ws.ipython_set_running(true);
    check(relaunch_cmd.find("-m IPython") != std::string::npos,
          "IPython 面板命令：重启命令生成新的启动命令");
    ws.key(command_key('j'));
    check(!ws.ipython_panel_visible() && ws.ipython_running() &&
              ws.ipython_shell_id() == shell_id,
          "IPython 面板命令：view.ipython 再次触发隐藏面板但保留进程");
  }
  fs::remove(keybindings, kbec);
}

void test_terminal_generic_restart_paths(const fs::path& root) {
  const fs::path project = root / "term-generic-restart";
  fs::create_directories(project);
  PositionPainter painter;
  ui::Workspace plain(ui::Theme{});
  plain.set_metrics(painter.advance(), 16.0, painter.line_height(), painter.ascent());
  plain.resize(1280, 860);
  plain.open_folder(core::from_path(project));
  const int count = plain.term_tab_count();
  ui::KeyEvent term_key;
  term_key.ctrl = true;
  term_key.code = '`';
  plain.key(term_key);
  std::string dir;
  check(plain.term_wants_start(0, dir), "普通终端重启前置：打开终端请求启动 shell");
  plain.term_set_running(0, true);
  plain.key(term_key);  // 收起
  plain.key(term_key);  // 打开，running=true 不应重启
  check(!plain.term_wants_start(0, dir) && plain.term_tab_count() == count,
        "普通终端：仍在运行时收起再打开不重启");
  plain.text("stale_normal_cmd");
  plain.term_set_running(0, false);
  plain.key(term_key);  // 收起
  plain.key(term_key);  // 打开：通用死终端重启
  check(plain.term_tab_count() == count && plain.term_wants_start(0, dir),
        "普通死终端重新打开请求启动 shell 且不新建标签");
  plain.term_set_running(0, true);
  std::string restarted;
  plain.term_take_input(0, restarted);
  check(restarted.find("stale_normal_cmd") == std::string::npos &&
            restarted.find("-m IPython") == std::string::npos,
        "普通死终端重启丢弃残留 outbox 且不误启动 IPython");
  check(plain.ipython_shell_id() == 0 && !plain.ipython_panel_visible(),
        "普通终端重启路径不创建右侧 IPython 面板或专用 shell");
}

void test_ipython_dock_real_ipython_pty(const fs::path& root) {
  std::string python = test_python_command();
  if (python.empty()) python = std::string(core::shell::kPython);
  const platform::ExecResult resolved = platform::exec(
      core::shell::quote(python) + " -c " +
      core::shell::quote("import sys; print(sys.executable)"));
  std::string interpreter = resolved.out;
  const size_t first = interpreter.find_first_not_of(" \t\r\n");
  interpreter = first == std::string::npos ? std::string() : interpreter.substr(first);
  const size_t eol = interpreter.find_first_of("\r\n");
  if (eol != std::string::npos) interpreter.resize(eol);
  while (!interpreter.empty() && (interpreter.back() == ' ' || interpreter.back() == '\t'))
    interpreter.pop_back();
  if (resolved.code != 0 || interpreter.empty()) {
    std::printf("SKIP 无法解析测试用 Python 解释器绝对路径，跳过真实 IPython 控制台回归\n");
    return;
  }
  if (platform::exec(core::shell::quote(interpreter) + " -m IPython --version").code != 0) {
    std::printf("SKIP 解释器 %s 未安装 IPython，跳过真实 IPython 控制台回归\n",
                interpreter.c_str());
    return;
  }

  const fs::path project = root / "real-ipython-dock";
#ifdef _WIN32
  const fs::path script = project / "ipy run.py";
#else
  const fs::path script = project / core::to_path("ipy 运行.py");
#endif
  write_file(script, "alpha = 42\nprint(\"RUN_OK\", alpha)\nalpha * 2\n");
  core::Json settings = core::Json::object();
  settings.set("python.defaultInterpreterPath", core::Json(interpreter));
  write_file(project / ".vscode" / "settings.json", settings.dump());

  {
    platform::Shell probe;
    if (!probe.start(core::from_path(project), 80, 24)) {
      std::printf("SKIP 当前平台无法启动 PTY shell，跳过真实 IPython 控制台回归\n");
      return;
    }
    probe.stop();
  }

  PositionPainter painter;
  ui::Workspace ws(ui::Theme{});
  ws.set_metrics(painter.advance(), 16.0, painter.line_height(), painter.ascent());
  ws.resize(1280, 860);
  ws.tool_checker = [](const std::string& name) {
    return platform::exec(name + " --version").code == 0;
  };
  ws.open_folder(core::from_path(project));
  ws.open_path(core::from_path(script));

  std::map<int, std::unique_ptr<platform::Shell>> shells;
  struct ShellGuard {
    std::map<int, std::unique_ptr<platform::Shell>>* map;
    ~ShellGuard() {
      for (auto& [id, sh] : *map)
        if (sh) sh->stop();
    }
  } guard{&shells};
  std::string output;
  std::string input_log;
  std::string start_cmd_log;
  bool start_failed = false;
  const auto pump = [&] {
    const int ipy_id = ws.ipython_shell_id();
    if (ipy_id <= 0) return;
    std::unique_ptr<platform::Shell>& slot = shells[ipy_id];
    if (!slot) slot = std::make_unique<platform::Shell>();
    platform::Shell& sh = *slot;
    std::string dir;
    std::string cmd;
    if (ws.ipython_wants_kill() && sh.running()) {
      sh.stop();
      ws.ipython_set_running(false);
    }
    if (ws.ipython_wants_start(dir, cmd)) {
      start_cmd_log += cmd;
      start_cmd_log += '\n';
      if (!sh.start(dir, ws.ipython_cols(), ws.ipython_rows(), cmd)) start_failed = true;
      ws.ipython_set_running(sh.running());
    }
    if (sh.running()) {
      int cols = 0, rows = 0;
      if (ws.ipython_take_resize(cols, rows)) sh.resize(cols, rows);
      const std::string out = sh.read();
      if (!out.empty()) {
        output += out;
        ws.ipython_feed(out);
      }
      std::string in;
      if (ws.ipython_take_input(in)) {
        input_log += in;
        sh.write(in);
      }
      if (!sh.running()) ws.ipython_set_running(false);
    } else if (ws.ipython_running()) {
      ws.ipython_set_running(false);
    }
    ws.data_tick();
    ws.lsp_tick();
  };
  const auto tail = [](const std::string& text) {
    return text.size() > 2000 ? text.substr(text.size() - 2000) : text;
  };
  const auto dump = [&](const char* stage) {
    std::fprintf(stderr, "真实 IPython 控制台失败（%s），输出尾部:\n%s\n输入尾部:\n%s\n", stage,
                 tail(output).c_str(), tail(input_log).c_str());
  };
  const auto wait_for = [&](auto&& pred) {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(20);
    while (std::chrono::steady_clock::now() < deadline) {
      pump();
      if (start_failed) return false;
      if (pred()) return true;
      std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    pump();
    return false;
  };
  const auto find_var = [](const core::IpythonDataSnapshot& snap, const std::string& name) {
    for (const auto& v : snap.variables)
      if (v.name == name) return &v;
    return static_cast<const core::IpythonVariable*>(nullptr);
  };

  const int base_terms = ws.term_tab_count();
  ws.run_file_in_ipython();
  const bool ran = wait_for([&] { return output.find("RUN_OK 42") != std::string::npos; });
  if (!ran) {
    if (start_failed)
      std::printf("SKIP 当前平台 Shell 启动失败，跳过真实 IPython 控制台回归\n");
    else {
      dump("run_file_in_ipython 未出现 RUN_OK 42");
      check(false, "真实 IPython 控制台：在 IPython 中运行当前文件输出 RUN_OK 42");
    }
    return;
  }
  check(ws.ipython_panel_visible() && ws.term_tab_count() == base_terms &&
            !ws.ipython_focused() && ws.focus_area() == ui::Workspace::FocusArea::Editor,
        "真实 IPython 控制台：运行当前文件打开右侧面板且不抢编辑器焦点、不建底部标签");
  const int ipy_id = ws.ipython_shell_id();
  check(ipy_id > 0 && ws.ipython_running() &&
            start_cmd_log.find(interpreter) != std::string::npos &&
            start_cmd_log.find("-m IPython") != std::string::npos &&
            input_log.find("-m IPython") == std::string::npos,
        "真实 IPython 控制台：启动命令使用项目解释器 -m IPython");
  const bool snapped = wait_for([&] {
    const auto& snap = ws.ipython_data_snapshot();
    const auto* alpha = find_var(snap, "alpha");
    return alpha && alpha->summary == "42";
  });
  if (!snapped) dump("run_file_in_ipython 后快照未出现 alpha");
  check(snapped, "真实 IPython 控制台：%run -i 后变量快照进入右侧数据面板");
  {
    PositionPainter p;
    ws.draw(p);
    const ui::Rect dr = ws.ipython_data_rect();
    bool alpha_in_dock = false;
    for (const auto& e : p.entries)
      if (e.text == "alpha" && e.x >= dr.x && e.x <= dr.right() && e.baseline >= dr.y &&
          e.baseline <= dr.bottom())
        alpha_in_dock = true;
    check(alpha_in_dock && painter_has_text(p, "RUN_OK"),
          "真实 IPython 控制台：右侧面板显示数据变量与控制台输出");
  }

  ws.set_focus(ui::Workspace::FocusArea::Editor);
  goto_line(ws, 3);
  const size_t output_before_send = output.size();
  const size_t input_before_send = input_log.size();
  ui::KeyEvent send;
  send.ctrl = true;
  send.alt = true;
  send.key = ui::Key::Enter;
  ws.key(send);
  const bool got_eval = wait_for(
      [&] { return output.find("84", output_before_send) != std::string::npos; });
  if (!got_eval) dump("send_to_repl 未输出 84");
  check(got_eval && input_log.find("alpha * 2", input_before_send) != std::string::npos &&
            !ws.ipython_focused(),
        "真实 IPython 控制台：发送当前行到右侧控制台求值得到 84 且保持编辑器焦点");
  if (!got_eval) return;

  shells[ipy_id]->write(kIpythonSimplePrompt ? "exit()\r" : "exit()\n");
  const bool exited = wait_for(
      [&] { return !ws.ipython_running() && !shells[ipy_id]->running(); });
  if (!exited) dump("exit() 后 shell 未结束");
  check(exited, "真实 IPython 控制台：exit() 后 shell 随之退出");

  const size_t output_before_restart = output.size();
  const size_t input_before_restart = input_log.size();
  const size_t start_before_restart = start_cmd_log.size();
  ws.run_file_in_ipython();
  const bool rerun = wait_for(
      [&] { return output.find("RUN_OK 42", output_before_restart) != std::string::npos; });
  if (!rerun) dump("退出后再次运行未自动重启成功");
  check(rerun && ws.ipython_shell_id() == ipy_id && ws.term_tab_count() == base_terms &&
            !ws.ipython_focused() && ws.ipython_panel_visible(),
        "真实 IPython 控制台：退出后再次运行自动重启同一控制台并保持编辑器焦点");
  const std::string restart_cmd = start_cmd_log.substr(start_before_restart);
  const std::string restart_input = input_log.substr(input_before_restart);
  check(restart_cmd.find(interpreter) != std::string::npos &&
            restart_cmd.find("-m IPython") != std::string::npos &&
            restart_input.find("%run -i") != std::string::npos &&
            restart_input.find("-m IPython") == std::string::npos,
        "真实 IPython 控制台：自动重启先执行项目解释器启动命令再送入 %run -i");
  if (!rerun) return;

  // 重启清变量，清屏不清变量。
  const size_t prompt_before_restart = output.size();
  ws.restart_ipython();
  const bool restarted = wait_for([&] {
    return ws.ipython_running() && shells[ipy_id] && shells[ipy_id]->running() &&
           output.find("In [", prompt_before_restart) != std::string::npos;
  });
  if (!restarted) dump("restart_ipython 后新会话未就绪");
  check(restarted && ws.ipython_shell_id() == ipy_id && ws.ipython_data_snapshot().variables.empty(),
        "真实 IPython 控制台：重启后清空旧变量并复用同一控制台");
  if (!restarted) return;
  ws.set_focus(ui::Workspace::FocusArea::Ipython);
  const size_t out_before_fresh = output.size();
  ws.text(kIpythonSimplePrompt ? "fresh = 5\rprint('AFTER_RESTART')\r"
                               : "fresh = 5\nprint('AFTER_RESTART')\n");
  const bool fresh_ok = wait_for([&] {
    return output.find("AFTER_RESTART", out_before_fresh) != std::string::npos &&
           find_var(ws.ipython_data_snapshot(), "fresh") != nullptr;
  });
  if (!fresh_ok) dump("重启后新会话未接受新变量");
  check(fresh_ok && find_var(ws.ipython_data_snapshot(), "fresh") &&
            find_var(ws.ipython_data_snapshot(), "alpha") == nullptr,
        "真实 IPython 控制台：重启后旧变量已清空且新变量进入数据面板");
  if (!fresh_ok) return;
  // 桥接补全守护线程：向真实 IPython 进程查询当前命名空间的补全结果。
  {
    const fs::path bridge_path = core::to_path(ws.ipython_bridge_dir());
    core::Json req = core::Json::object();
    req.set("id", core::Json(777));
    req.set("code", core::Json("fres"));
    req.set("cursor_pos", core::Json(4));
    write_file(bridge_path / "complete_request.json", req.dump());
    bool bridge_ok = false;
    std::vector<std::string> bridge_matches;
    for (int i = 0; i < 200 && !bridge_ok; ++i) {
      pump();
      std::this_thread::sleep_for(std::chrono::milliseconds(20));
      const fs::path resp_path = bridge_path / "complete_response.json";
      if (!fs::exists(resp_path)) continue;
      std::string err;
      const core::Json resp = core::Json::parse(read_file(resp_path), &err);
      if (!err.empty() || !resp.is_object()) continue;
      const core::Json* id = resp.find("id");
      if (!id || !id->is_number() || static_cast<int>(id->number()) != 777) continue;
      if (const core::Json* list = resp.find("matches"); list && list->is_array()) {
        for (const core::Json& item : *list->array_items())
          if (item.is_string()) bridge_matches.push_back(item.str());
      }
      bridge_ok = true;
    }
    check(bridge_ok &&
              std::find(bridge_matches.begin(), bridge_matches.end(), "fresh") !=
                  bridge_matches.end(),
          "真实 IPython 控制台：桥接补全守护线程返回当前命名空间变量 fresh");
  }
  ws.clear_ipython();
  {
    PositionPainter cp;
    ws.draw(cp);
    check(!painter_has_text(cp, "AFTER_RESTART") && ws.ipython_running() &&
              shells[ipy_id]->running(),
          "真实 IPython 控制台：清空控制台只清屏不杀进程");
  }
  const size_t out_before_clear_eval = output.size();
  ws.text(kIpythonSimplePrompt ? "print('CLEAR_OK', fresh * 2)\r"
                               : "print('CLEAR_OK', fresh * 2)\n");
  const bool clear_eval = wait_for(
      [&] { return output.find("CLEAR_OK 10", out_before_clear_eval) != std::string::npos; });
  check(clear_eval, "真实 IPython 控制台：清屏后仍可继续求值（变量保留）");
  if (!clear_eval) return;
  check(ws.ipython_shell_id() == ipy_id && ws.ipython_running(),
        "真实 IPython 控制台：清屏后仍复用同一 shell id");
  for (auto& [id, sh] : shells)
    if (sh && sh->running()) sh->stop();
  check(!shells[ipy_id]->running(), "真实 IPython 控制台：结束时停掉 shell 无遗留");
}

void test_ipython_bridge_launch_injection(const fs::path& root) {
  const fs::path project = root / "ipython-bridge-launch";
  const fs::path script = project / "main.py";
  write_file(script, "alpha = 1\n");
  const fs::path fake_python =
      project / core::to_path("环境 解释器") / core::to_path("python 3");
  write_file(fake_python, "placeholder\n");
  const std::string fake_utf8 = core::from_path(fake_python);
  core::Json settings = core::Json::object();
  settings.set("python.defaultInterpreterPath", core::Json(fake_utf8));
  write_file(project / ".vscode" / "settings.json", settings.dump());
  const std::string quoted_python = core::shell::quote(fake_utf8);
  const std::string expected_bridge = core::ipython_bridge_dir(core::from_path(project));
  const fs::path bridge_path = core::to_path(expected_bridge);
  const fs::path startup_script =
      core::to_path(core::cache_dir()) / "ipython" / "profile_default" / "startup" /
      "00_quanta_bridge.py";

  PositionPainter painter;
  auto make_ws = [&](ui::Workspace& ws) {
    ws.set_metrics(painter.advance(), 16.0, painter.line_height(), painter.ascent());
    ws.resize(1280, 860);
    ws.tool_checker = [](const std::string& cmd) {
      return cmd.find(" -m IPython") != std::string::npos &&
             cmd.find("环境 解释器") != std::string::npos;
    };
  };

  // 首次发送自动展开右侧 dock、启动专用控制台且不抢编辑器焦点。
  {
    ui::Workspace send_ws(ui::Theme{});
    make_ws(send_ws);
    send_ws.open_folder(core::from_path(project));
    send_ws.open_path(core::from_path(script));
    send_ws.set_focus(ui::Workspace::FocusArea::Editor);
    send_ws.send_to_repl();
    check(send_ws.ipython_panel_visible() && !send_ws.ipython_focused() &&
              send_ws.focus_area() == ui::Workspace::FocusArea::Editor &&
              send_ws.term_tab_count() == 1,
          "桥接启动注入：发送代码自动展开右侧 dock 且不抢编辑器焦点/不建底部标签");
    std::string dir;
    std::string launch;
    check(send_ws.ipython_wants_start(dir, launch), "桥接启动注入：发送代码触发专用 shell 启动");
    send_ws.ipython_set_running(true);
    std::string payload;
    check(send_ws.ipython_take_input(payload), "桥接启动注入：代码进入输入队列");
    check(launch.find(quoted_python) != std::string::npos &&
              launch.find("-m IPython") != std::string::npos &&
              payload == (kIpythonSimplePrompt ? "alpha = 1\r" : "alpha = 1\n"),
          "桥接启动注入：自动启动使用项目解释器并送入当前行");
  }

  ui::Workspace ws(ui::Theme{});
  make_ws(ws);
  ws.open_folder(core::from_path(project));
  ws.open_path(core::from_path(script));
  ws.toggle_repl();
  check(ws.ipython_panel_visible() &&
            ws.focus_area() == ui::Workspace::FocusArea::Ipython,
        "桥接启动注入：toggle_repl 打开右侧面板并聚焦控制台");
  std::string dir;
  std::string launch;
  check(ws.ipython_wants_start(dir, launch), "桥接启动注入：右侧专用控制台请求启动 shell");
  const int ipy_id = ws.ipython_shell_id();
  ws.ipython_set_running(true);
  check(launch.find(quoted_python) != std::string::npos &&
            launch.find("-m IPython") != std::string::npos,
        "桥接启动注入：右侧控制台优先项目解释器 -m IPython");
  check(launch.find("QUANTA_BRIDGE_DIR=") != std::string::npos &&
            launch.find(core::shell::env_prefix("QUANTA_BRIDGE_DIR", expected_bridge)) !=
                std::string::npos &&
            launch.find("MPLCONFIGDIR=") != std::string::npos &&
            launch.find(core::shell::env_prefix(
                            "MPLCONFIGDIR", core::cache_dir() + "/matplotlib")) !=
                std::string::npos &&
            launch.find(core::shell::env_prefix("MPLBACKEND", "Agg")) != std::string::npos &&
            launch.find("PYTHONIOENCODING=") != std::string::npos &&
            launch.find("IPYTHONDIR=") != std::string::npos &&
            launch.find("--ipython-dir=") != std::string::npos &&
            launch.find("--InteractiveShellApp.exec_files=") != std::string::npos &&
            launch.find("00_quanta_bridge.py") != std::string::npos,
        "桥接启动注入：启动命令包含桥目录/MPL 环境变量并显式 exec_files 加载桥接脚本");
  check(!ws.ipython_bridge_dir().empty() && ws.ipython_bridge_dir() == expected_bridge &&
            fs::exists(startup_script),
        "桥接启动注入：保存 bridge 目录并写出启动脚本");

  // 旧会话残留的快照/图必须在下一次启动（关闭再打开轨迹上的死控制台）时清掉。
  write_file(bridge_path / "snapshot.json",
             R"({"version":1,"vars":[],"figures":[],"error":"old"})");
  write_file(bridge_path / "figures" / "fig_0001.png", "old");
  ws.set_focus(ui::Workspace::FocusArea::Ipython);
  ws.text("stale_bridge_input");
  ws.ipython_set_running(false);
  ws.toggle_ipython_panel();  // 关闭只隐藏
  check(!ws.ipython_panel_visible() && ws.ipython_shell_id() == ipy_id,
        "桥接启动注入：关闭面板只隐藏并保留控制台 shell id");
  ws.toggle_ipython_panel();  // 死控制台再次打开：重启并重新安装桥接
  std::string restarted_cmd;
  check(ws.ipython_panel_visible() && ws.ipython_shell_id() == ipy_id &&
            ws.ipython_wants_start(dir, restarted_cmd) && !ws.ipython_running(),
        "桥接启动注入：再次打开死控制台复用同一 shell id 并重新请求启动");
  ws.ipython_set_running(true);
  std::string restarted;
  check(restarted_cmd.find(core::shell::env_prefix("QUANTA_BRIDGE_DIR", expected_bridge)) !=
                std::string::npos &&
            (!ws.ipython_take_input(restarted) ||
             restarted.find("stale_bridge_input") == std::string::npos),
        "桥接启动注入：重启重新注入桥接环境并丢弃旧 outbox");
  check(!fs::exists(bridge_path / "snapshot.json") &&
            !fs::exists(bridge_path / "figures" / "fig_0001.png"),
        "桥接启动注入：重启清掉旧 snapshot 与旧图");

  // 切换工作区后旧桥标识、快照、控制台屏幕与 shell id 不能串到新项目。
  ws.ipython_feed("\x1b[2J\x1b[H" "HOLD_WORKSPACE_CONSOLE\r\n");
  write_file(bridge_path / "snapshot.json",
             R"({"version":1,"vars":[],"figures":[],"error":"old"})");
  const fs::path other_project = root / "ipython-bridge-other";
  write_file(other_project / "main.py", "other = 1\n");
  ws.open_folder(core::from_path(other_project));
  check(ws.ipython_bridge_dir().empty() && !ws.ipython_bridge_active() &&
            !fs::exists(bridge_path / "snapshot.json") &&
            ws.ipython_data_snapshot().variables.empty() &&
            !ws.ipython_data_snapshot().valid &&
            ws.ipython_shell_id() == 0 && !ws.ipython_running(),
        "桥接启动注入：切换工作区清空 bridge 目录、旧快照、控制台 shell 与数据");
  {
    PositionPainter p;
    ws.draw(p);
    check(!painter_has_text(p, "HOLD_WORKSPACE_CONSOLE") &&
              painter_has_text(p, "在 IPython 中运行代码后"),
          "桥接启动注入：切换工作区清空旧控制台屏幕与数据面板");
  }
  ws.open_path(core::from_path(other_project / "main.py"));
  ws.set_focus(ui::Workspace::FocusArea::Editor);
  ws.send_to_repl();
  std::string new_dir;
  check(ws.ipython_panel_visible() && !ws.ipython_focused() &&
            ws.ipython_shell_id() > 0 && ws.ipython_shell_id() != ipy_id &&
            ws.ipython_wants_start(new_dir) && fs::path(new_dir) == other_project,
        "桥接启动注入：切换工作区后下一次发送分配新 shell id 并从新工作区启动");

  // 旧 ProcessHost 分支共用桥接环境与重启清理。
  {
    RecordingProcessHost host;
    ui::Workspace real(ui::Theme{});
    real.set_repl_host(&host);
    real.tool_checker = ws.tool_checker;
    real.open_folder(core::from_path(project));
    real.open_path(core::from_path(script));
    real.toggle_repl();
    const std::string prefix_bridge = core::shell::env_prefix("QUANTA_BRIDGE_DIR", expected_bridge);
    check(host.commands.size() == 1 &&
              host.commands.front().find(prefix_bridge) != std::string::npos &&
              host.commands.front().find(core::shell::env_prefix("MPLBACKEND", "Agg")) !=
                  std::string::npos &&
              host.commands.front().find(core::shell::env_prefix(
                                             "MPLCONFIGDIR", core::cache_dir() + "/matplotlib")) !=
                  std::string::npos &&
              host.commands.front().find("--simple-prompt") != std::string::npos,
          "桥接启动注入：旧 ProcessHost 分支共用桥接环境");
    write_file(bridge_path / "snapshot.json",
               R"({"version":1,"vars":[],"figures":[],"error":"old"})");
    host.alive = false;
    real.toggle_repl();
    check(host.commands.size() == 2 && !fs::exists(bridge_path / "snapshot.json"),
          "桥接启动注入：旧 ProcessHost 重启也清掉旧 snapshot");
  }
  {
    RecordingProcessHost host;
    ui::Workspace plain(ui::Theme{});
    plain.set_repl_host(&host);
    plain.tool_checker = [](const std::string&) { return false; };
    plain.open_folder(core::from_path(project));
    plain.open_path(core::from_path(script));
    plain.toggle_repl();
    check(host.commands.size() == 1 &&
              host.commands.front().find(" -i") != std::string::npos &&
              host.commands.front().find("QUANTA_BRIDGE_DIR=") == std::string::npos &&
              host.commands.front().find("MPLBACKEND=") == std::string::npos &&
              host.commands.front().find("PYTHONIOENCODING=") != std::string::npos &&
              host.commands.front().find("IPYTHONDIR=") != std::string::npos,
          "桥接启动注入：旧 ProcessHost 纯 Python -i 回退不安装桥接也不注入桥接环境");
    check(plain.ipython_bridge_dir().empty() && !plain.ipython_bridge_active(),
          "桥接启动注入：纯 Python 回退时 bridge 目录为空");
  }
}

void test_ipython_plot_mode_setting(const fs::path& root) {
  const fs::path inline_project = root / "ipython-plot-mode-inline";
  write_file(inline_project / "demo.py", "x = 1\n");
  ui::Workspace ws_inline(ui::Theme{});
  ws_inline.set_metrics(8, 16, 20, 15);
  ws_inline.resize(1280, 860);
  ws_inline.tool_checker = [](const std::string& cmd) {
    return cmd.find(" -m IPython") != std::string::npos;
  };
  ws_inline.open_folder(core::from_path(inline_project));
  ws_inline.open_path(core::from_path(inline_project / "demo.py"));
  ws_inline.toggle_repl();
  std::string dir_inline;
  std::string launch_inline;
  check(ws_inline.ipython_wants_start(dir_inline, launch_inline),
        "IPython 绘图模式：默认 inline 可启动控制台");
  check(ws_inline.settings().ipython_plot_mode() == "inline" &&
            launch_inline.find(core::shell::env_prefix("QUANTA_IPYTHON_PLOT_MODE", "inline")) !=
                std::string::npos &&
            launch_inline.find(core::shell::env_prefix("MPLBACKEND", "Agg")) !=
                std::string::npos,
        "IPython 绘图模式：默认 inline 启动传入 inline 模式与 Agg 后端");
  ws_inline.ipython_set_running(true);
  {
    PositionPainter painter;
    ws_inline.draw(painter);
    bool saw_label = false;
    bool saw_inline = false;
    double combo_x = 0.0;
    double combo_y = 0.0;
    for (const auto& e : painter.entries) {
      if (e.text == "绘图") saw_label = true;
      if (e.text == "内嵌") {
        saw_inline = true;
        combo_x = e.x + 4.0;
        combo_y = e.baseline - painter.ascent() + painter.line_height() / 2.0;
      }
    }
    check(saw_label && saw_inline, "IPython 绘图模式：面板顶部显示 绘图 下拉框");
    if (saw_inline) {
      ws_inline.mouse_down(combo_x, combo_y, false);
      ws_inline.mouse_up(combo_x, combo_y);
      PositionPainter menu;
      ws_inline.draw(menu);
      PositionPainter::Entry popup_opt{};
      for (const auto& e : menu.entries) {
        if (e.text == "弹窗") {
          popup_opt = e;
          break;
        }
      }
      check(!popup_opt.text.empty(), "IPython 绘图模式：下拉框列出 内嵌/弹窗 选项");
      if (popup_opt.text.empty()) return;
      ws_inline.mouse_down(popup_opt.x + 4.0,
                           popup_opt.baseline - menu.ascent() + menu.line_height() / 2.0,
                           false);
      ws_inline.mouse_up(popup_opt.x + 4.0,
                         popup_opt.baseline - menu.ascent() + menu.line_height() / 2.0);
      check(ws_inline.settings().ipython_plot_mode() == "popup",
            "IPython 绘图模式：下拉选择弹窗立即切换设置并重启控制台");
      std::string dir_after;
      std::string launch_after;
      check(ws_inline.ipython_wants_start(dir_after, launch_after) &&
                launch_after.find(core::shell::env_prefix("QUANTA_IPYTHON_PLOT_MODE", "popup")) !=
                    std::string::npos &&
                launch_after.find("MPLBACKEND=") == std::string::npos,
            "IPython 绘图模式：下拉选择弹窗后自动重启并传入 popup 后端配置");
    }
  }

  const fs::path popup_project = root / "ipython-plot-mode-popup";
  write_file(popup_project / "demo.py", "x = 1\n");
  write_file(popup_project / ".quanta" / "settings.json",
             R"({"ipython_plot_mode":"popup"})");
  ui::Workspace ws_popup(ui::Theme{});
  ws_popup.set_metrics(8, 16, 20, 15);
  ws_popup.resize(1280, 860);
  ws_popup.tool_checker = [](const std::string& cmd) {
    return cmd.find(" -m IPython") != std::string::npos;
  };
  ws_popup.open_folder(core::from_path(popup_project));
  ws_popup.open_path(core::from_path(popup_project / "demo.py"));
  check(ws_popup.settings().ipython_plot_mode() == "popup",
        "IPython 绘图模式：项目设置可加载 popup 模式");
  ws_popup.toggle_repl();
  std::string dir_popup;
  std::string launch_popup;
  check(ws_popup.ipython_wants_start(dir_popup, launch_popup),
        "IPython 绘图模式：popup 模式可启动控制台");
  check(launch_popup.find(core::shell::env_prefix("QUANTA_IPYTHON_PLOT_MODE", "popup")) !=
            std::string::npos &&
            launch_popup.find("MPLBACKEND=") == std::string::npos,
        "IPython 绘图模式：popup 启动传入 popup 模式且不锁 MPLBACKEND=Agg");
  ws_popup.ipython_set_running(true);
}

void test_ipython_bridge_real_e2e(const fs::path& root) {
  const auto normalize_python = [](const std::string& value) {
    if (value.find('/') == std::string::npos && value.find('\\') == std::string::npos) return value;
    return core::from_path(fs::absolute(core::to_path(value)).lexically_normal());
  };
  std::string python;
  for (const char* env_name : {"QUANTA_TEST_DATA_PYTHON", "QUANTA_TEST_PYTHON"}) {
    const char* configured = std::getenv(env_name);
    if (!configured || !*configured) continue;
    const std::string candidate = normalize_python(configured);
    if (platform::exec(core::shell::quote(candidate) + " -m IPython --version").code == 0) {
      python = candidate;
      break;
    }
  }
  if (python.empty()) {
    for (const char* candidate : {"python3", "python"}) {
      if (platform::exec(std::string(candidate) + " -m IPython --version").code == 0) {
        python = candidate;
        break;
      }
    }
  }
  bool direct_ipython = false;
  if (python.empty()) {
    if (platform::exec("ipython3 --version").code == 0) {
      direct_ipython = true;
    } else {
      std::printf(
          "SKIP 未找到带 IPython 的测试解释器，跳过真实 IPython 数据桥接回归\n");
      return;
    }
  }
  const std::string ipy_prefix =
      direct_ipython ? std::string("ipython3") : core::shell::quote(python) + " -m IPython";
  std::printf("真实 IPython 数据桥接：使用 %s\n", ipy_prefix.c_str());

  const fs::path project = root / "ipython-bridge-e2e";
  fs::create_directories(project);
  const std::string project_utf8 = core::from_path(project);
  const std::string ipydir = core::from_path(project / "ipython-config");
  std::string bridge_dir;
  std::string install_error;
  if (!core::install_ipython_bridge(project_utf8, ipydir, bridge_dir, &install_error)) {
    std::printf("FAIL 真实 IPython 数据桥接：install_ipython_bridge 失败: %s\n",
                install_error.c_str());
    ++g_failed;
    return;
  }
  const fs::path snapshot_path = core::to_path(bridge_dir) / "snapshot.json";
  const std::string mpl_dir = core::cache_dir() + "/matplotlib";
  const std::string launch_env =
      core::shell::env_prefix("PYTHONIOENCODING", "utf-8") +
      core::shell::env_prefix("IPYTHONDIR", ipydir) +
      core::shell::env_prefix("QUANTA_BRIDGE_DIR", bridge_dir) +
      core::shell::env_prefix("QUANTA_IPYTHON_PLOT_MODE", "inline") +
      core::shell::env_prefix("MPLBACKEND", "Agg") +
      core::shell::env_prefix("MPLCONFIGDIR", mpl_dir);

  platform::ProcessHost host;
  struct KillGuard {
    platform::ProcessHost& host;
    ~KillGuard() { host.kill(); }
  } kill_guard{host};
  const std::string bridge_script =
      core::from_path(core::to_path(ipydir) / "profile_default" / "startup" /
                      "00_quanta_bridge.py");
  host.start(launch_env + ipy_prefix +
             " --ipython-dir=" + core::shell::quote(ipydir) +
             " --InteractiveShellApp.exec_files=" + core::shell::quote(bridge_script) +
             " --simple-prompt --no-banner --no-confirm-exit");

  std::string output;
  auto overall_deadline = std::chrono::steady_clock::now() + std::chrono::seconds(20);
  const auto poll_child = [&] {
    output += host.take_output();
    host.poll();
  };
  const auto find_var = [](const core::IpythonDataSnapshot& snap, const std::string& name)
      -> const core::IpythonVariable* {
    for (const auto& variable : snap.variables)
      if (variable.name == name) return &variable;
    return nullptr;
  };
  core::IpythonDataSnapshot last_snap;
  const auto wait_snapshot = [&](auto&& predicate) {
    for (;;) {
      poll_child();
      last_snap = core::parse_ipython_data_snapshot(read_file(snapshot_path), nullptr);
      if (last_snap.valid && predicate(last_snap)) return true;
      if (std::chrono::steady_clock::now() >= overall_deadline) return false;
      if (!host.running()) {
        poll_child();
        last_snap = core::parse_ipython_data_snapshot(read_file(snapshot_path), nullptr);
        return last_snap.valid && predicate(last_snap);
      }
      std::this_thread::sleep_for(std::chrono::milliseconds(25));
    }
  };
  const auto tail = [](const std::string& text) {
    return text.size() > 2000 ? text.substr(text.size() - 2000) : text;
  };
  const auto dump_failure = [&](const char* stage) {
    std::fprintf(stderr,
                 "真实 IPython 数据桥接失败（%s），snapshot.error=[%s]，输出尾部:\n%s\n",
                 stage, last_snap.error.c_str(), tail(output).c_str());
    check(false, stage);
  };
  const auto python_probe = [&](const std::string& code) {
    const std::string command =
        direct_ipython
            ? std::string("ipython3 -c ") + core::shell::quote(code)
            : core::shell::env_prefix("MPLCONFIGDIR", mpl_dir) + core::shell::quote(python) +
                  " -c " + core::shell::quote(code);
    return platform::exec(command);
  };
  const auto png_ok = [](const std::string& path) {
    std::ifstream in(core::to_path(path), std::ios::binary);
    unsigned char magic[8] = {};
    in.read(reinterpret_cast<char*>(magic), sizeof(magic));
    return in.gcount() == 8 && magic[0] == 0x89 && magic[1] == 'P' && magic[2] == 'N' &&
           magic[3] == 'G';
  };
  const auto fig_seq = [](const std::string& file) {
    const size_t fig = file.rfind("fig_");
    const size_t dot = file.rfind(".png");
    if (fig == std::string::npos || dot == std::string::npos || dot <= fig + 4) return -1;
    const std::string digits = file.substr(fig + 4, dot - fig - 4);
    if (digits.empty()) return -1;
    for (char c : digits)
      if (c < '0' || c > '9') return -1;
    return std::stoi(digits);
  };

  host.write("alpha = 42\nitems = [1, 2, 3]\n");
  if (!wait_snapshot([&](const auto& snap) {
        return find_var(snap, "alpha") && find_var(snap, "items");
      })) {
    dump_failure("真实 IPython 桥接：执行 alpha/items 后写出快照");
    return;
  }
  const auto* alpha = find_var(last_snap, "alpha");
  const auto* items = find_var(last_snap, "items");
  bool internal_var = false;
  for (const auto& variable : last_snap.variables) {
    if (variable.name == "In" || variable.name == "Out" || variable.name == "get_ipython" ||
        variable.name == "exit" || variable.name == "quit" || variable.name == "open" ||
        (!variable.name.empty() && variable.name[0] == '_'))
      internal_var = true;
  }
  check(last_snap.error.empty() && alpha && alpha->type == "int" && alpha->shape.empty() &&
            alpha->summary == "42",
        "真实 IPython 桥接：alpha 的 type/shape/summary 正确");
  check(items && items->type == "list" && items->shape.empty() &&
            items->summary.find("[1, 2, 3]") != std::string::npos,
        "真实 IPython 桥接：items 的 type/shape/summary 正确");
  check(!internal_var, "真实 IPython 桥接：过滤下划线变量与 IPython 内置名");

  host.write("duck = type('DuckTable', (), {'columns': ['name', 'value'], "
             "'head': lambda self, n=5: self, "
             "'to_string': lambda self, **kw: 'name value\\nrow1 10\\nrow2 20'})()\n");
  if (!wait_snapshot([&](const auto& snap) { return find_var(snap, "duck") != nullptr; })) {
    dump_failure("真实 IPython 桥接：鸭子类型表格对象预览");
    return;
  }
  const auto* duck = find_var(last_snap, "duck");
  check(duck && duck->type == "DuckTable" && !duck->preview.empty() &&
            duck->preview.find("name value") != std::string::npos &&
            duck->preview.find("row1 10") != std::string::npos &&
            duck->preview.find("row2 20") != std::string::npos,
        "真实 IPython 桥接：鸭子类型表格生成表格预览");

  host.write("alpha = 43\nbeta = 'new value'\n");
  if (!wait_snapshot([&](const auto& snap) {
        const auto* a = find_var(snap, "alpha");
        return a && a->summary == "43" && find_var(snap, "beta") != nullptr;
      })) {
    dump_failure("真实 IPython 桥接：修改变量后刷新快照");
    return;
  }
  const auto* alpha_updated = find_var(last_snap, "alpha");
  const auto* beta = find_var(last_snap, "beta");
  int alpha_count = 0;
  for (const auto& variable : last_snap.variables)
    if (variable.name == "alpha") ++alpha_count;
  check(alpha_updated && alpha_updated->summary == "43" && alpha_count == 1 && beta &&
            beta->type == "str" && beta->summary.find("new value") != std::string::npos &&
            find_var(last_snap, "items") != nullptr,
        "真实 IPython 桥接：变量值更新且变量列表刷新");

  // 用户覆盖内建名或桥接曾用名时，helper 的独立 globals 不应被 user_ns 劫持。
  host.write("a = 1\nopen = 2\nb = 5\n");
  if (!wait_snapshot([&](const auto& snap) {
        const auto* a = find_var(snap, "a");
        const auto* b = find_var(snap, "b");
        return a && b && a->summary == "1" && b->summary == "5" && snap.error.empty();
      })) {
    dump_failure("真实 IPython 桥接：用户覆盖 open 后仍刷新快照");
    return;
  }
  check(last_snap.error.empty() && find_var(last_snap, "a") && find_var(last_snap, "b") &&
            find_var(last_snap, "open") == nullptr,
        "真实 IPython 桥接：open=2 不劫持写文件且 open 按 skip_names 过滤");
  host.write("list = 7\nc = 6\n");
  if (!wait_snapshot([&](const auto& snap) {
        const auto* c = find_var(snap, "c");
        return c && c->summary == "6" && snap.error.empty();
      })) {
    dump_failure("真实 IPython 桥接：用户覆盖 list 后仍刷新快照");
    return;
  }
  check(last_snap.error.empty() && find_var(last_snap, "a") && find_var(last_snap, "b") &&
            find_var(last_snap, "c"),
        "真实 IPython 桥接：list=7 后桥接继续更新且已有变量仍在");
  check(find_var(last_snap, "list") == nullptr,
        "真实 IPython 桥接：被用户遮蔽的内置名 list 按 skip_names 过滤");
  host.write("_q_os = None\n_q_json = None\nd = 8\n");
  if (!wait_snapshot([&](const auto& snap) {
        const auto* d = find_var(snap, "d");
        return d && d->summary == "8" && snap.error.empty();
      })) {
    dump_failure("真实 IPython 桥接：用户覆盖 _q_* 后仍刷新快照");
    return;
  }
  check(last_snap.error.empty() && find_var(last_snap, "d") &&
            find_var(last_snap, "_q_os") == nullptr &&
            find_var(last_snap, "_q_json") == nullptr,
        "真实 IPython 桥接：_q_os/_q_json 置空后仍刷新且下划线变量被过滤");
  host.write("type = 'x'\nlen = 3\ne = 9\n");
  if (!wait_snapshot([&](const auto& snap) {
        const auto* e = find_var(snap, "e");
        return e && e->summary == "9" && snap.error.empty();
      })) {
    dump_failure("真实 IPython 桥接：用户覆盖 type/len 后仍刷新快照");
    return;
  }
  check(last_snap.error.empty() && find_var(last_snap, "e"),
        "真实 IPython 桥接：type/len 被覆盖后新变量仍进入快照");
  check(find_var(last_snap, "type") == nullptr && find_var(last_snap, "len") == nullptr,
        "真实 IPython 桥接：被用户遮蔽的内置名 type/len 按 skip_names 过滤");
  host.write("print('BRIDGE_SESSION_ALIVE')\nf = 10\n");
  if (!wait_snapshot([&](const auto& snap) {
        const auto* f = find_var(snap, "f");
        return f && f->summary == "10" && snap.error.empty() &&
               output.find("BRIDGE_SESSION_ALIVE") != std::string::npos;
      })) {
    dump_failure("真实 IPython 桥接：劫持后会话仍可执行并持续刷新");
    return;
  }
  check(last_snap.error.empty() && find_var(last_snap, "f") &&
            output.find("BRIDGE_SESSION_ALIVE") != std::string::npos,
        "真实 IPython 桥接：覆盖内建名后 print/execute 正常且快照持续刷新");

  const bool have_pandas = python_probe("import pandas").code == 0;
  if (have_pandas) {
    host.write("import pandas as pd\ndf = pd.DataFrame({'a':[1,2,3],'b':[4,5,6]})\n");
    if (!wait_snapshot([&](const auto& snap) { return find_var(snap, "df") != nullptr; })) {
      dump_failure("真实 IPython 桥接：pandas DataFrame 预览");
      return;
    }
    const auto* df = find_var(last_snap, "df");
    const bool has_table = df && df->type == "DataFrame" &&
                           df->shape.find("3") != std::string::npos &&
                           df->shape.find("2") != std::string::npos &&
                           df->preview.find("a") != std::string::npos &&
                           df->preview.find("b") != std::string::npos;
    const size_t newlines =
        static_cast<size_t>(std::count(df->preview.begin(), df->preview.end(), '\n'));
    check(has_table && newlines >= 3 && df->preview.find("4") != std::string::npos &&
              df->preview.find("6") != std::string::npos,
          "真实 IPython 桥接：pandas DataFrame type/shape/3 行预览正确");
  } else {
    std::printf(
        "SKIP 所选解释器无法 import pandas，跳过真实 pandas 表格预览验证\n");
  }

  if (python_probe("import matplotlib; import matplotlib.pyplot as plt").code == 0) {
    host.write("import matplotlib; matplotlib.use('Agg'); import matplotlib.pyplot as plt; "
               "plt.plot([1,2],[3,4]); plt.show()\n");
    if (!wait_snapshot([&](const auto& snap) {
          return snap.figures.size() == 1 && fig_seq(snap.figures[0].file) == 1;
        })) {
      dump_failure("真实 IPython 桥接：matplotlib 图快照");
      return;
    }
    const std::string first_file = bridge_dir + "/" + last_snap.figures[0].file;
    check(last_snap.figures[0].file.rfind("figures/", 0) == 0 &&
              fs::exists(core::to_path(first_file)) &&
              png_ok(first_file),
          "真实 IPython 桥接：plt.show() 后保存 PNG 且文件头合法");

    host.write("plt.plot([5,6],[7,8])\n");
    if (!wait_snapshot([&](const auto& snap) {
          return snap.figures.size() == 2 &&
                 fig_seq(snap.figures[0].file) == 1 &&
                 fig_seq(snap.figures[1].file) == 2;
        })) {
      dump_failure("真实 IPython 桥接：第二张图序号递增");
      return;
    }
    check(png_ok(bridge_dir + "/" + last_snap.figures[1].file),
          "真实 IPython 桥接：第二张图序号递增且 PNG 合法");

    std::string more_plots;
    for (int i = 0; i < 10; ++i) more_plots += "plt.plot([1,2],[3,4])\n";
    host.write(more_plots);
    if (!wait_snapshot([&](const auto& snap) {
          if (snap.figures.size() != 10) return false;
          int min_seq = 1 << 30;
          int max_seq = -1;
          for (const auto& figure : snap.figures) {
            const int seq = fig_seq(figure.file);
            if (seq < 0) return false;
            if (seq < min_seq) min_seq = seq;
            if (seq > max_seq) max_seq = seq;
          }
          return min_seq == 3 && max_seq == 12;
        })) {
      dump_failure("真实 IPython 桥接：只保留最近 10 张图");
      return;
    }
    check(!fs::exists(core::to_path(bridge_dir + "/figures/fig_0001.png")) &&
              !fs::exists(core::to_path(bridge_dir + "/figures/fig_0002.png")) &&
              fs::exists(core::to_path(bridge_dir + "/figures/fig_0012.png")),
          "真实 IPython 桥接：保留最近 10 张图并删除更早文件");

    // inline 模式下即使用户代码试图切 GUI 后端，也必须锁回 Agg 并立即返回提示符。
    if (have_pandas) {
      host.write("import matplotlib, matplotlib.pyplot as plt\n"
                 "matplotlib.use('TkAgg')\n"
                 "print('MPL_BACKEND', matplotlib.get_backend())\n"
                 "df.plot()\n"
                 "print('AFTER_DFPLOT')\n");
      const auto agg_backend = [&] {
        const std::string_view out = output;
        for (const char* name : {"MPL_BACKEND Agg", "MPL_BACKEND agg"}) {
          if (out.find(name) != std::string_view::npos) return true;
        }
        return false;
      };
      if (!wait_snapshot([&](const auto& snap) {
            return agg_backend() && output.find("AFTER_DFPLOT") != std::string::npos &&
                   snap.figures.size() == 10 && fig_seq(snap.figures.back().file) == 13;
          })) {
        dump_failure("真实 IPython 桥接：df.plot() 非阻塞并返回提示符");
        return;
      }
      check(agg_backend() && output.find("AFTER_DFPLOT") != std::string::npos,
            "真实 IPython 桥接：inline 模式 df.plot() 锁回 Agg 并立即返回提示符");
    } else {
      std::printf("SKIP 所选解释器无法 import pandas，跳过 df.plot() 非阻塞回归\n");
    }
  } else {
    std::printf(
        "SKIP 所选解释器无法 import matplotlib，跳过真实 matplotlib 图快照验证\n");
  }

  const fs::path run_file = project / "bridge_run.py";
  write_file(run_file, "gamma = 7\n");
  const std::string abs_run = core::from_path(fs::absolute(run_file).lexically_normal());
  std::string escaped_run;
  for (char c : abs_run) {
    if (c == '\\' || c == '"') escaped_run.push_back('\\');
    escaped_run.push_back(c);
  }
  host.write("%run -i \"" + escaped_run + "\"\n");
  const bool got_gamma = wait_snapshot([&](const auto& snap) {
    const auto* gamma = find_var(snap, "gamma");
    return gamma && gamma->type == "int" && gamma->summary == "7";
  });
  if (!got_gamma) {
    dump_failure("真实 IPython 桥接：%run -i 文件后变量进入快照");
    return;
  }
  check(true, "真实 IPython 桥接：%run -i 文件后 gamma 出现在快照");

  // 桥目录被删后不能静默每 cell 重试刷屏，也不能拖垮会话：stderr 只警告一次。
  std::error_code remove_ec;
  fs::remove_all(core::to_path(bridge_dir), remove_ec);
  const size_t warn_begin = output.size();
  host.write("write_fail_probe = 1\nwrite_fail_probe = 2\nprint('AFTER_WRITE_FAIL')\n");
  const auto count_occurrences = [](const std::string& text, const std::string& needle) {
    size_t count = 0;
    size_t pos = 0;
    while ((pos = text.find(needle, pos)) != std::string::npos) {
      ++count;
      pos += needle.size();
    }
    return count;
  };
  bool saw_after_fail = false;
  while (std::chrono::steady_clock::now() < overall_deadline) {
    poll_child();
    if (output.find("AFTER_WRITE_FAIL", warn_begin) != std::string::npos) {
      saw_after_fail = true;
      break;
    }
    if (!host.running()) break;
    std::this_thread::sleep_for(std::chrono::milliseconds(25));
  }
  poll_child();
  const std::string fail_output = output.substr(warn_begin);
  check(saw_after_fail &&
            count_occurrences(fail_output, "Quanta IPython bridge:") == 1,
        "真实 IPython 桥接：无法写 snapshot 时只向 stderr 警告一次且会话继续运行");

  host.write("exit()\n");
  const auto exit_deadline = std::chrono::steady_clock::now() + std::chrono::seconds(3);
  while (host.running() && std::chrono::steady_clock::now() < exit_deadline) {
    poll_child();
    if (!host.running()) break;
    std::this_thread::sleep_for(std::chrono::milliseconds(25));
  }
  poll_child();
  check(!host.running(), "真实 IPython 桥接：exit() 后进程正常退出");
  host.kill();

  // popup 模式在真实 IPython 中验证：显式 show 与 df.plot() 都出独立窗口，
  // 图只进图集并标记 inline=false，控制台不再内嵌。
  if (python_probe("import matplotlib; import matplotlib.pyplot as plt").code != 0) {
    std::printf("SKIP 所选解释器无法 import matplotlib，跳过真实弹窗模式回归\n");
  } else {
    std::string retry_error;
    if (!core::install_ipython_bridge(project_utf8, ipydir, bridge_dir, &retry_error)) {
      std::printf("FAIL 真实 IPython 弹窗模式：重装桥接失败: %s\n", retry_error.c_str());
      ++g_failed;
      return;
    }
    const std::string popup_env =
        core::shell::env_prefix("PYTHONIOENCODING", "utf-8") +
        core::shell::env_prefix("IPYTHONDIR", ipydir) +
        core::shell::env_prefix("QUANTA_BRIDGE_DIR", bridge_dir) +
        core::shell::env_prefix("QUANTA_IPYTHON_PLOT_MODE", "popup") +
        core::shell::env_prefix("MPLCONFIGDIR", mpl_dir);
    host.start(popup_env + ipy_prefix +
               " --ipython-dir=" + core::shell::quote(ipydir) +
               " --InteractiveShellApp.exec_files=" + core::shell::quote(bridge_script) +
               " --simple-prompt --no-banner --no-confirm-exit");
    output.clear();
    last_snap = {};
    overall_deadline = std::chrono::steady_clock::now() + std::chrono::seconds(20);
    host.write("import matplotlib; print('POPUP_BACKEND', matplotlib.get_backend())\n");
    if (!wait_snapshot([&](const auto&) {
          return output.find("POPUP_BACKEND ") != std::string::npos;
        })) {
      dump_failure("真实 IPython 弹窗模式：启动并选择 GUI 后端");
      return;
    }
    std::string popup_backend;
    {
      const size_t at = output.find("POPUP_BACKEND ");
      const size_t end = output.find_first_of("\r\n", at + 14);
      popup_backend = output.substr(at + 14, end == std::string::npos ? std::string::npos
                                                                        : end - at - 14);
      while (!popup_backend.empty() && (popup_backend.back() == ' ' ||
                                        popup_backend.back() == '\r'))
        popup_backend.pop_back();
    }
    if (popup_backend != "TkAgg" && popup_backend != "tkagg") {
      std::printf("SKIP 当前弹窗后端 %s 非 TkAgg，跳过真实弹窗回归\n", popup_backend.c_str());
      return;
    }
    const size_t show_before = output.size();
    host.write(
        "import matplotlib.pyplot as plt, time; fig = plt.figure(); "
        "plt.plot([1,2],[3,4]); "
        "fig.canvas.manager.window.after(350, lambda w=fig.canvas.manager.window: "
        "w.tk.call(w.protocol('WM_DELETE_WINDOW'))); "
        "t = time.time(); plt.show(); "
        "print('POPUP_SHOW_RETURNED', round(time.time()-t,2))\n");
    const bool show_ok = wait_snapshot([&](const auto& snap) {
      return output.find("POPUP_SHOW_RETURNED", show_before) != std::string::npos &&
             snap.figures.size() == 1 && fig_seq(snap.figures.back().file) == 1 &&
             !snap.figures.back().inline_ok;
    });
    double waited = 0.0;
    if (const size_t at = output.find("POPUP_SHOW_RETURNED", show_before);
        at != std::string::npos)
      waited = std::strtod(output.c_str() + at + 20, nullptr);
    const std::string show_delta = output.substr(show_before);
    check(show_ok && waited >= 0.15 && waited < 5.0 &&
              show_delta.find("quanta-image;") == std::string::npos &&
              show_delta.find("__QIMG_") == std::string::npos,
          "真实 IPython 弹窗模式：plt.show() 弹窗并阻塞到关窗，不进控制台内嵌");
    if (!show_ok) return;

    if (have_pandas) {
      const size_t df_before = output.size();
      host.write(
          "import pandas as pd, matplotlib.pyplot as plt; "
          "pdf = pd.DataFrame({'a':[1,2,3],'b':[4,5,6]}); pdf.plot(); "
          "print('POPUP_DFPLOT', bool(plt.get_fignums()), "
          "plt.gcf().canvas.manager.window.winfo_viewable())\n");
      const bool df_ok = wait_snapshot([&](const auto& snap) {
        return output.find("POPUP_DFPLOT", df_before) != std::string::npos &&
               snap.figures.size() == 2 && fig_seq(snap.figures.back().file) == 2 &&
               !snap.figures.back().inline_ok;
      });
      const std::string df_delta = output.substr(df_before);
      check(df_ok && df_delta.find("POPUP_DFPLOT True 1") != std::string::npos &&
                df_delta.find("quanta-image;") == std::string::npos &&
                df_delta.find("__QIMG_") == std::string::npos,
            "真实 IPython 弹窗模式：df.plot() 不调用 show 也弹原生窗口且不内嵌");
      if (!df_ok) return;
      host.write("plt.close('all'); print('POPUP_CLOSED')\n");
      if (!wait_snapshot([&](const auto&) {
            return output.find("POPUP_CLOSED", df_before) != std::string::npos;
          })) {
        dump_failure("真实 IPython 弹窗模式：关闭图形窗口");
        return;
      }
    } else {
      std::printf("SKIP 所选解释器无法 import pandas，跳过弹窗模式 df.plot() 回归\n");
    }
    host.write("exit()\n");
    const auto popup_exit_deadline = std::chrono::steady_clock::now() + std::chrono::seconds(3);
    while (host.running() && std::chrono::steady_clock::now() < popup_exit_deadline) {
      poll_child();
      if (!host.running()) break;
      std::this_thread::sleep_for(std::chrono::milliseconds(25));
    }
    poll_child();
    check(!host.running(), "真实 IPython 弹窗模式：exit() 后进程正常退出");
    host.kill();
  }
}

void test_git_show_version_rules() {
  // 版本内容读取：文件不存在 / 0 字节文件 / 瞬时读失败 三种情况必须区分，
  // 否则一次读失败会把整个文件渲染成新增。
  const auto run = [](const std::string& out, const std::string& size) {
    return [out, size](const std::string& cmd) -> std::string {
      if (cmd.find("cat-file -s") != std::string::npos) return size;
      if (cmd.find(" show ") != std::string::npos) return out;
      return std::string();
    };
  };
  std::string got;
  check(ui::ws_detail::git_show_version(run("int a;\n", ""), "'.'", "HEAD:./a.cpp", "", got) &&
            got == "int a;\n",
        "版本读取：有内容直接返回");
  got = "旧值";
  check(ui::ws_detail::git_show_version(run("", ""), "'.'", "HEAD:./a.cpp", "", got) &&
            got.empty(),
        "版本读取：cat-file 也查不到 → 该版本没有这个文件，视作空内容");
  check(ui::ws_detail::git_show_version(run("", "0\n"), "'.'", ":./a.cpp", "", got) &&
            got.empty(),
        "版本读取：0 字节文件视作空内容而不是失败");
  check(!ui::ws_detail::git_show_version(run("", "42\n"), "'.'", ":./a.cpp", "", got),
        "版本读取：文件有内容却读不出来 → 重试后报失败，不伪装成空文件");
}

void test_git_command_prefix() {
  // 后台 git 命令串要带 GIT_OPTIONAL_LOCKS=0 / GIT_TERMINAL_PROMPT=0 前缀，
  // 但绝不能写进进程环境——否则内置终端和任务里的 git 会失去密码提示。
  const std::string base = "git -C x status";
  const std::string cmd = platform::git_command(base);
  check(cmd.find("GIT_OPTIONAL_LOCKS=0") != std::string::npos &&
            cmd.find("GIT_TERMINAL_PROMPT=0") != std::string::npos &&
            cmd.size() > base.size() &&
            cmd.compare(cmd.size() - base.size(), base.size(), base) == 0,
        "git 命令串带后台安全前缀且原命令不变");
  // 先清干净，避免宿主环境已导出时断言退化成恒真
  set_env("GIT_OPTIONAL_LOCKS", "");
  set_env("GIT_TERMINAL_PROMPT", "");
  ui::Workspace ws(ui::resolve_theme("Quanta Light"));
  platform::HostServices svc;
  platform::bind_workspace_host(ws, svc, "headless", "gdb", false);
  check(std::getenv("GIT_OPTIONAL_LOCKS") == nullptr,
        "绑定工作区宿主不改写进程环境 GIT_OPTIONAL_LOCKS（内置终端里的 git 仍可交互）");
  check(std::getenv("GIT_TERMINAL_PROMPT") == nullptr,
        "绑定工作区宿主不改写进程环境 GIT_TERMINAL_PROMPT（内置终端里的 git 仍可交互）");
#ifdef _WIN32
  // cmd 在整行解析期就展开 %VAR%，所以用执行期的 `set VAR` 查值
  const std::string child =
      platform::exec(platform::git_command("set GIT_TERMINAL_PROMPT&&set GIT_OPTIONAL_LOCKS")).out;
#else
  // 链路里第二段命令也必须拿到环境（export 覆盖整组，而不是只作用于第一条命令）。
  const std::string child =
      platform::exec(platform::git_command(
                         "sh -c 'printf %s $GIT_TERMINAL_PROMPT' && "
                         "sh -c 'printf %s $GIT_OPTIONAL_LOCKS'"))
          .out;
#endif
#ifdef _WIN32
  check(child.find("GIT_TERMINAL_PROMPT=0") != std::string::npos &&
            child.find("GIT_OPTIONAL_LOCKS=0") != std::string::npos,
        "git 命令前缀经 cmd 传给子进程");
#else
  check(child.find("00") != std::string::npos,
        "git 命令前缀经 shell 传给子进程（含链式命令的每一段）");
#endif
}

void test_rebased_git_workflow(const fs::path& root) {
  if (platform::exec("git --version").code != 0) {
    std::printf("SKIP 未安装 git，跳过 Rebased Git 集成回归\n");
    return;
  }
  const fs::path repo = root / "rebased-git";
  std::error_code ec;
  fs::create_directories(repo, ec);
  const auto git_sh = [&](const std::string& args) {
    return platform::exec("git -C " + std::string(core::shell::quote(repo.string())) + " " + args);
  };
  check(git_sh("init -b main").code == 0, "初始化测试 git 仓库");
  git_sh("config user.name TestUser");
  git_sh("config user.email test@example.com");
  write_file(repo / "app.cpp", "int v = 1;\nint k = 2;\n");
  git_sh("add app.cpp");
  git_sh("commit -m \"init commit\"");

  // 制造分支与二次提交，形成真实历史和工作区修改
  git_sh("checkout -b feat");
  write_file(repo / "feat.cpp", "int feat = 1;\n");
  git_sh("add feat.cpp");
  git_sh("commit -m \"feat: add feature\"");
  git_sh("checkout main");
  write_file(repo / "app.cpp", "int v = 10;\nint k = 2;\n");

  ui::Workspace ws(ui::resolve_theme("Quanta Light"));
  ws.set_git_runner([](const std::string& cmd) { return platform::exec(cmd).out; });
  ws.resize(1280, 860);
  ws.set_metrics(8, 16, 20, 15);
  ws.open_folder(repo.string());
  for (int i = 0; i < 2000 && ws.scm_change_count() == 0; ++i) {
    ws.poll_scm();
    std::this_thread::sleep_for(std::chrono::milliseconds(2));
  }
  check(ws.scm_change_count() == 1, "SCM 自动检测真实 git 仓库工作区改动");

  // 状态栏 Git Graph 快捷入口：显示当前分支，点击打开提交图谱标签页。
  {
    PositionPainter sp;
    ws.draw(sp);
    PositionPainter::Entry gg;
    for (const auto& e : sp.entries)
      if (e.baseline > 820 && e.text == "Git Graph") gg = e;
    check(!gg.text.empty(), "状态栏显示当前分支旁的 Git Graph 入口");
    if (!gg.text.empty()) ws.mouse_down(gg.x + 1, gg.baseline - 7, false);
    check(ws.tab_count() >= 1, "点击状态栏 Git Graph 打开提交图谱标签页");
    ui::KeyEvent close_log;
    close_log.ctrl = true;
    close_log.code = 'w';
    ws.key(close_log);
  }

  // 1) 通过活动栏切换到 SCM 面板并点击 app.cpp 打开工作区 DiffView（带 Hunk 暂存按钮）
  ws.toggle_scm();
  const auto find_text = [&](std::string_view needle, double min_x = 0.0) {
    PositionPainter pp;
    ws.draw(pp);
    for (const auto& e : pp.entries) {
      if (e.x >= min_x && e.text.find(needle) != std::string::npos) return e;
    }
    return PositionPainter::Entry{};
  };
  const auto app_entry = find_text("app.cpp");
  check(!app_entry.text.empty(), "SCM 面板显示工作区修改文件 app.cpp");
  ws.mouse_down(app_entry.x + 10, app_entry.baseline - 4, false);

  const auto hunk_btn = find_text("暂存块", 288.0);
  check(!hunk_btn.text.empty(), "工作区 DiffView 展示 Hunk 级暂存按钮");
  ws.mouse_down(hunk_btn.x + 8, hunk_btn.baseline - 4, false);
  for (int i = 0; i < 2000; ++i) {
    ws.poll_scm();
    std::this_thread::sleep_for(std::chrono::milliseconds(2));
    if (git_sh("diff --cached --name-only").out.find("app.cpp") != std::string::npos) break;
  }
  check(git_sh("diff --cached --name-only").out.find("app.cpp") != std::string::npos,
        "点击 + 暂存块 真正把单块修改暂存到 git index");

  // 2) 点击 SCM 内联提交框输入消息并用 Ctrl+Enter 提交，再点击「日志」打开 GitLogView
  const auto hint_entry = find_text("提交消息");
  check(!hint_entry.text.empty(), "SCM 面板展示内联提交输入框");
  ws.mouse_down(hint_entry.x + 8, hint_entry.baseline, false);
  ws.text("chore: update v");
  ui::KeyEvent c_enter;
  c_enter.ctrl = true;
  c_enter.key = ui::Key::Enter;
  ws.key(c_enter);
  check(git_sh("log -1 --pretty=%s").out.find("chore: update v") != std::string::npos,
        "SCM 内联提交框 Ctrl+Enter 写入 git 仓库");

  const auto log_btn = find_text("日志");
  check(!log_btn.text.empty(), "SCM 标题栏展示 Git 日志按钮");
  ws.mouse_down(log_btn.x + 6, log_btn.baseline - 4, false);
  for (int i = 0; i < 2000; ++i) {
    PositionPainter pp;
    ws.draw(pp);
    const bool saw_log = std::any_of(pp.entries.begin(), pp.entries.end(), [](const auto& e) {
      return e.text.find("chore: update v") != std::string::npos;
    });
    if (saw_log) break;
    std::this_thread::sleep_for(std::chrono::milliseconds(2));
  }
  // 选中 chore: update v 提交行，验证改动文件列表与详情
  const auto commit_entry = find_text("chore: update v", 288.0);
  if (!commit_entry.text.empty()) ws.mouse_down(commit_entry.x + 10, commit_entry.baseline - 4, false);
  PositionPainter pp_log;
  ws.draw(pp_log);
  const bool saw_commits = std::any_of(pp_log.entries.begin(), pp_log.entries.end(), [](const auto& e) {
    return e.text.find("chore: update v") != std::string::npos;
  }) && std::any_of(pp_log.entries.begin(), pp_log.entries.end(), [](const auto& e) {
    return e.text.find("feat: add feature") != std::string::npos;
  });
  const bool saw_file_stat = std::any_of(pp_log.entries.begin(), pp_log.entries.end(), [](const auto& e) {
    return e.text == "app.cpp";
  });
  check(saw_commits && saw_file_stat,
        "GitLogView 在主编辑区标签页渲染多分支历史图谱与选中提交的改动文件");
  {
    // 只看图谱行（x > 288 避开侧栏分支条/状态栏各自那条 "main"）
    const bool saw_ref_pill = std::any_of(pp_log.entries.begin(), pp_log.entries.end(),
                                          [](const auto& e) {
                                            return e.x > 288.0 && e.text == "main";
                                          });
    const bool saw_full_ref = std::any_of(pp_log.entries.begin(), pp_log.entries.end(),
                                          [](const auto& e) {
                                            return e.text.find("refs/heads/") != std::string::npos ||
                                                   e.text.find("refs/remotes/") != std::string::npos;
                                          });
    check(saw_ref_pill && !saw_full_ref,
          "Git 图谱 ref 胶囊显示短名 main，而不是 --decorate=full 的 refs/heads/main");
  }

  // 回归：点击 GitLogView 右侧改动文件触发 add_tab 扩容 tabs_ 后不得解引用悬垂 Tab* t。
  {
    PositionPainter::Entry file_entry{};
    for (const auto& e : pp_log.entries) {
      if (e.text == "app.cpp" && e.x > 600.0 && e.baseline > 180.0) {
        file_entry = e;
        break;
      }
    }
    check(!file_entry.text.empty(), "GitLogView 详情区定位到 app.cpp 改动项");
    const int before_tabs = ws.tab_count();
    ws.mouse_down(file_entry.x + 12, file_entry.baseline - 4, false);
    PositionPainter pp_diff;
    ws.draw(pp_diff);
    check(ws.tab_count() >= before_tabs + 1,
          "GitLogView 点击改动文件触发 tabs_ 扩容不崩溃并成功打开对比标签页");
    // 回到 Git 日志标签页准备后续渲染/Blame 测试
    ws.mouse_down(log_btn.x + 6, log_btn.baseline - 4, false);
    PositionPainter pp_back;
    ws.draw(pp_back);
  }

  // 版本对比（branch compare）：选基准 HEAD、目标分支 feat，列出差异文件并打开并排 diff。
  {
    PositionPainter pp_tab;
    ws.draw(pp_tab);
    for (const auto& e : pp_tab.entries) {
      if (e.text == "Git 日志" && e.baseline < 65.0) {
        ws.mouse_down(e.x + 5, e.baseline - 4, false);
        break;
      }
    }
    PositionPainter pp_logbar;
    ws.draw(pp_logbar);
    PositionPainter::Entry cmp_btn{};
    for (const auto& e : pp_logbar.entries) {
      if (e.text == "对比" && e.x > 288.0 && e.baseline < 140.0) {
        cmp_btn = e;
        break;
      }
    }
    check(!cmp_btn.text.empty(), "GitLogView 工具栏提供版本对比入口");
    ws.mouse_down(cmp_btn.x + 4, cmp_btn.baseline - 4, false);
    PositionPainter pp_pick_base;
    ws.draw(pp_pick_base);
    ws.text("HEAD");
    ui::KeyEvent pick_base;
    pick_base.key = ui::Key::Enter;
    ws.key(pick_base);
    PositionPainter pp_pick_target;
    ws.draw(pp_pick_target);
    const bool pick_target_open =
        std::any_of(pp_pick_target.entries.begin(), pp_pick_target.entries.end(),
                    [](const auto& e) { return e.text.find("选择对比目标版本") != std::string::npos; });
    ws.text("分支 feat");
    ui::KeyEvent pick_target;
    pick_target.key = ui::Key::Enter;
    ws.key(pick_target);
    PositionPainter pp_cmp;
    ws.draw(pp_cmp);
    bool cmp_header = false;
    bool cmp_file = false;
    PositionPainter::Entry feat_file{};
    for (const auto& e : pp_cmp.entries) {
      if (e.text.find("HEAD") != std::string::npos &&
          e.text.find("feat") != std::string::npos && e.baseline > 60.0 && e.baseline < 200.0)
        cmp_header = true;
      if (e.text == "feat.cpp") {
        cmp_file = true;
        feat_file = e;
      }
    }
    check(pick_target_open && cmp_header && cmp_file,
          "GitLogView 版本对比列出两个版本之间的改动文件");
    const int before_tabs = ws.tab_count();
    if (cmp_file) ws.mouse_down(feat_file.x + 4, feat_file.baseline - 4, false);
    PositionPainter pp_cmp_diff;
    ws.draw(pp_cmp_diff);
    const bool saw_new_file_content =
        std::any_of(pp_cmp_diff.entries.begin(), pp_cmp_diff.entries.end(), [](const auto& e) {
          return e.text.find("feat =") != std::string::npos;
        });
    check(ws.tab_count() > before_tabs && saw_new_file_content,
          "点击版本对比中的文件打开并排 Diff 并显示目标版本内容");
    ws.mouse_down(log_btn.x + 6, log_btn.baseline - 4, false);
    PositionPainter pp_cmp_back;
    ws.draw(pp_cmp_back);
    ui::KeyEvent esc_cmp;
    esc_cmp.key = ui::Key::Escape;
    ws.key(esc_cmp);
  }

  // 双击 Git 图谱中的提交：不再打开首个文件，而是展示父提交↔当前提交的完整对比文件树
  {
    PositionPainter pp_log;
    ws.draw(pp_log);
    PositionPainter::Entry feat_commit{};
    for (const auto& e : pp_log.entries) {
      if (e.text.find("feat: add feature") != std::string::npos && e.x > 288.0 &&
          e.baseline > 120.0 && e.baseline < 320.0) {
        feat_commit = e;
        break;
      }
    }
    check(!feat_commit.text.empty(), "Git 图谱定位到 feat 提交行");
    const int before_tabs = ws.tab_count();
    if (!feat_commit.text.empty())
      ws.mouse_down(feat_commit.x + 4, feat_commit.baseline - 4, false, false, false, true);
    PositionPainter pp_commit_cmp;
    ws.draw(pp_commit_cmp);
    bool commit_header = false;
    bool commit_listed = false;
    PositionPainter::Entry commit_file{};
    for (const auto& e : pp_commit_cmp.entries) {
      if (e.text.find("父提交") != std::string::npos && e.baseline < 220.0) commit_header = true;
      if (e.text == "feat.cpp") {
        commit_listed = true;
        commit_file = e;
      }
    }
    check(commit_header && commit_listed,
          "双击提交行打开父提交↔当前提交的完整文件夹对比列表");
    if (commit_listed) ws.mouse_down(commit_file.x + 4, commit_file.baseline - 4, false);
    PositionPainter pp_commit_diff;
    ws.draw(pp_commit_diff);
    bool commit_diff_content = false;
    for (const auto& e : pp_commit_diff.entries)
      if (e.text.find("feat =") != std::string::npos) commit_diff_content = true;
    check(ws.tab_count() > before_tabs && commit_diff_content,
          "提交对比中点击任意文件打开对应 Diff");
    PositionPainter pp_commit_tabs;
    ws.draw(pp_commit_tabs);
    for (const auto& e : pp_commit_tabs.entries) {
      if (e.text == "Git 日志" && e.baseline < 65.0) {
        ws.mouse_down(e.x + 5, e.baseline - 4, false);
        break;
      }
    }
    PositionPainter pp_commit_back;
    ws.draw(pp_commit_back);
    for (const auto& e : pp_commit_back.entries) {
      if (e.text == "返回提交") {
        ws.mouse_down(e.x + 4, e.baseline - 4, false);
        break;
      }
    }
    PositionPainter pp_commit_log;
    ws.draw(pp_commit_log);
  }

  // 3) 真实渲染 GitLogView + SCM 到 PNG 并验证 Alt+B Blame 边栏
  {
    cairo_surface_t* s = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, 1280, 860);
    cairo_t* cr = cairo_create(s);
    ui::CairoPainter cp(cr, 1280, 860, 15);
    ws.set_metrics(cp.advance(), cp.advance_wide(), cp.line_height(), cp.ascent());
    ws.draw(cp);
    cairo_surface_write_to_png(s, "build/agent/rebased-git-log.png");
    cairo_destroy(cr);
    cairo_surface_destroy(s);
  }
  ws.open_or_focus((repo / "app.cpp").string());
  ui::KeyEvent alt_b;
  alt_b.alt = true;
  alt_b.code = 'b';
  ws.key(alt_b);
  PositionPainter pp_blame;
  ws.draw(pp_blame);

  // 4) SCM 标题栏 ↓ 按钮悬停提示与异步拉取错误 toast 验证
  {
    const auto pull_btn = find_text("↓");
    check(!pull_btn.text.empty(), "SCM 标题栏展示 ↓ 拉取按钮");
    ws.mouse_move(pull_btn.x + 2, pull_btn.baseline - 4);
    const auto tip_entry = find_text("拉取 (git pull)");
    check(!tip_entry.text.empty(), "悬停 SCM ↓ 按钮立即显示「拉取 (git pull)」提示");

    ws.set_git_runner([](const std::string& cmd) -> std::string {
      if (cmd.find("pull --ff-only") != std::string::npos) {
        return "fatal: could not read Username for 'http://example': Device not configured\n"
               "hint: configure credential helper\n";
      }
      return "## main\n";
    });
    ws.mouse_down(pull_btn.x + 2, pull_btn.baseline - 4, false);
    bool saw_err_toast = false;
    for (int i = 0; i < 1000; ++i) {
      ws.poll_scm();
      PositionPainter pp_toast;
      ws.draw(pp_toast);
      for (const auto& e : pp_toast.entries) {
        if (e.text.find("fatal: could not read Username") != std::string::npos) {
          saw_err_toast = true;
          break;
        }
      }
      if (saw_err_toast) break;
      std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
    check(saw_err_toast, "点击 SCM ↓ 按钮异步执行 pull 且 toast 优先展示 fatal 真实错误而非 hint");
  }
  const bool saw_blame = std::any_of(pp_blame.entries.begin(), pp_blame.entries.end(), [](const auto& e) {
    return e.text.find("TestUser") != std::string::npos;
  });
  check(saw_blame, "Alt+B 打开编辑器 Git Blame 边栏并展示作者与提交哈希");

  // 4) 验证仓库相对路径面包屑 + SCM 焦点隔离（点击编辑器/标签/终端后不残留输入框焦点）
  fs::create_directories(repo / "src" / "ui", ec);
  {
    std::ofstream out(repo / "src" / "ui" / "widget.cpp");
    out << "void widget_fn() {}\n";
  }
  ws.open_or_focus((repo / "src" / "ui" / "widget.cpp").string());
  PositionPainter pp_crumb;
  ws.draw(pp_crumb);
  const auto saw_src =
      std::find_if(pp_crumb.entries.begin(), pp_crumb.entries.end(),
                   [](const auto& e) { return e.text == "src" && e.baseline < 100.0; });
  const auto saw_ui =
      std::find_if(pp_crumb.entries.begin(), pp_crumb.entries.end(),
                   [](const auto& e) { return e.text == "ui" && e.baseline < 100.0; });
  check(saw_src != pp_crumb.entries.end() && saw_ui != pp_crumb.entries.end(),
        "面包屑展示相对仓库根目录的多级目录层级");
  if (saw_ui != pp_crumb.entries.end()) {
    ws.mouse_down(saw_ui->x + 4, saw_ui->baseline - 4, false);
    PositionPainter pp_pick;
    ws.draw(pp_pick);
    const bool opened_dir_picker =
        std::any_of(pp_pick.entries.begin(), pp_pick.entries.end(),
                    [](const auto& e) { return e.text == "widget.cpp"; });
    check(opened_dir_picker, "点击面包屑目录段弹出同级文件选择器");
    ui::KeyEvent esc;
    esc.key = ui::Key::Escape;
    ws.key(esc);
  }
  const auto hint2 = find_text("提交消息");
  check(!hint2.text.empty(), "再次定位 SCM 提交框");
  ws.mouse_down(hint2.x + 8, hint2.baseline, false);
  ws.mouse_down(400, 48, false);  // 点击顶部标签栏（在编辑器外部）
  ws.text("Q");
  PositionPainter pp_after_tab;
  ws.draw(pp_after_tab);
  const bool leaked_to_scm =
      std::any_of(pp_after_tab.entries.begin(), pp_after_tab.entries.end(),
                  [](const auto& e) { return e.text == "Q" && e.x < 288.0; });
  check(!leaked_to_scm, "点击 SCM 面板外（标签栏等）正确释放提交框焦点，后续按键不再串入提交框");

  // 5) cherry-pick 冲突：SCM 操作条识别 CHERRY_PICK_HEAD，点「中止」把仓库带回干净状态
  {
    // 上一段 pull 失败用例把 runner 换成了 mock，这里恢复真实 git
    ws.set_git_runner([](const std::string& cmd) { return platform::exec(cmd).out; });
    check(git_sh("checkout main").code == 0, "切换到 main 准备 cherry-pick 冲突场景");
    check(git_sh("checkout -b cp-source").code == 0, "创建 cp-source 分支");
    write_file(repo / "app.cpp", "int v = 100;\nint k = 2;\n");
    git_sh("add app.cpp");
    git_sh("commit -m \"cp: rewrite v\"");
    git_sh("checkout main");
    write_file(repo / "app.cpp", "int v = 200;\nint k = 2;\n");
    git_sh("add app.cpp");
    git_sh("commit -m \"main: rewrite v\"");
    check(git_sh("cherry-pick cp-source").code != 0, "布置 cherry-pick 冲突（git 回报非零）");

    ws.toggle_scm();  // 关
    ws.toggle_scm();  // 开，触发 scm_refresh()
    PositionPainter::Entry abort_btn{};
    bool saw_cp_title = false;
    for (int i = 0; i < 2000; ++i) {
      ws.poll_scm();
      PositionPainter pp_cp;
      ws.draw(pp_cp);
      for (const auto& e : pp_cp.entries) {
        if (e.x >= 288.0) continue;
        if (e.text == "拣选中") saw_cp_title = true;
        if (e.text == "中止") abort_btn = e;
      }
      if (saw_cp_title && !abort_btn.text.empty()) break;
      std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
    check(saw_cp_title, "cherry-pick 冲突时 SCM 操作条显示拣选中");
    check(!abort_btn.text.empty(), "cherry-pick 冲突时 SCM 操作条提供中止按钮");
    if (!abort_btn.text.empty()) ws.mouse_down(abort_btn.x + 4, abort_btn.baseline - 4, false);
    for (int i = 0; i < 2000; ++i) {
      ws.poll_scm();
      if (git_sh("rev-parse -q --verify CHERRY_PICK_HEAD").code != 0) break;
      std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
    check(git_sh("rev-parse -q --verify CHERRY_PICK_HEAD").code != 0 &&
              git_sh("status --porcelain").out.find("app.cpp") == std::string::npos &&
              read_file(repo / "app.cpp") == "int v = 200;\nint k = 2;\n",
          "SCM 操作条「中止」执行 cherry-pick --abort 并恢复工作区");
  }

  // 6) 非法分支名在本地就被拦下：不新建分支，并提示原因
  {
    ui::KeyEvent enter_cb;
    enter_cb.key = ui::Key::Enter;
    const std::string before = git_sh("branch --list").out;
    PositionPainter::Entry branch_entry{};
    {
      PositionPainter pp;
      ws.draw(pp);
      for (const auto& e : pp.entries) {
        if (e.x < 288.0 && e.text == "main") {
          branch_entry = e;
          break;
        }
      }
    }
    check(!branch_entry.text.empty(), "SCM 分支条显示当前分支 main");
    if (!branch_entry.text.empty()) {
      ws.mouse_down(branch_entry.x + 4, branch_entry.baseline - 4, false);
      PositionPainter pp_pick;
      ws.draw(pp_pick);
      ws.text("新建分支");
      ws.key(enter_cb);
      ws.text("bad..name");
      ws.key(enter_cb);
    }
    check(git_sh("branch --list").out == before, "非法分支名 bad..name 不会创建任何分支");
    PositionPainter pp_toast;
    ws.draw(pp_toast);
    const bool saw_problem = std::any_of(pp_toast.entries.begin(), pp_toast.entries.end(),
                                         [](const auto& e) {
                                           return e.text.find("分支名不能包含") != std::string::npos;
                                         });
    check(saw_problem, "非法分支名提示具体原因而不丢给 git 报错");
  }

  // 7) linked worktree：.git 是文件，仍能认出 cherry-pick 冲突并显示操作条
  {
    const fs::path wt = root / "rebased-git-wt";
    check(git_sh("worktree add -b wt-conflict " + std::string(core::shell::quote(wt.string()))).code ==
              0,
          "创建 linked worktree 用于验证 .git 文件解析");
    const auto wt_sh = [&](const std::string& args) {
      return platform::exec("git -C " + std::string(core::shell::quote(wt.string())) + " " + args);
    };
    write_file(wt / "app.cpp", "int v = 300;\nint k = 2;\n");
    wt_sh("add app.cpp");
    wt_sh("commit -m \"wt: rewrite v\"");
    check(wt_sh("cherry-pick cp-source").code != 0, "布置 worktree 内的 cherry-pick 冲突");

    ui::Workspace ws_wt(ui::resolve_theme("Quanta Light"));
    ws_wt.set_git_runner([](const std::string& cmd) { return platform::exec(cmd).out; });
    ws_wt.resize(1280, 860);
    ws_wt.set_metrics(8, 16, 20, 15);
    ws_wt.open_folder(wt.string());
    ws_wt.toggle_scm();
    bool saw_wt_title = false;
    for (int i = 0; i < 2000 && !saw_wt_title; ++i) {
      ws_wt.poll_scm();
      PositionPainter pp_wt;
      ws_wt.draw(pp_wt);
      for (const auto& e : pp_wt.entries) {
        if (e.x < 288.0 && e.text == "拣选中") {
          saw_wt_title = true;
          break;
        }
      }
      if (!saw_wt_title) std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
    check(saw_wt_title, "linked worktree 的 .git 文件解析后仍能识别 cherry-pick 冲突");
    wt_sh("cherry-pick --abort");
    git_sh("worktree remove --force " + std::string(core::shell::quote(wt.string())));
  }

  // 8) git am 冲突：操作条显示「打补丁中」，中止走 git am --abort（不能误发 rebase --abort）
  {
    const fs::path patch = root / "cp.patch";
    write_file(patch, git_sh("format-patch -1 cp-source --stdout").out);
    check(git_sh("am " + std::string(core::shell::quote(patch.string()))).code != 0,
          "布置 git am 冲突（git 回报非零）");
    ui::Workspace ws_am(ui::resolve_theme("Quanta Light"));
    ws_am.set_git_runner([](const std::string& cmd) { return platform::exec(cmd).out; });
    ws_am.resize(1280, 860);
    ws_am.set_metrics(8, 16, 20, 15);
    ws_am.open_folder(repo.string());
    ws_am.toggle_scm();
    PositionPainter::Entry am_abort{};
    bool saw_am_title = false;
    for (int i = 0; i < 2000; ++i) {
      ws_am.poll_scm();
      PositionPainter pp_am;
      ws_am.draw(pp_am);
      for (const auto& e : pp_am.entries) {
        if (e.x >= 288.0) continue;
        if (e.text == "打补丁中") saw_am_title = true;
        if (e.text == "中止") am_abort = e;
      }
      if (saw_am_title && !am_abort.text.empty()) break;
      std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
    check(saw_am_title, "git am 冲突时 SCM 操作条显示打补丁中");
    check(!am_abort.text.empty(), "git am 冲突时 SCM 操作条提供中止按钮");
    if (!am_abort.text.empty()) ws_am.mouse_down(am_abort.x + 4, am_abort.baseline - 4, false);
    for (int i = 0; i < 2000; ++i) {
      ws_am.poll_scm();
      if (!fs::exists(repo / ".git" / "rebase-apply")) break;
      std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
    check(!fs::exists(repo / ".git" / "rebase-apply") &&
              read_file(repo / "app.cpp") == "int v = 200;\nint k = 2;\n",
          "SCM 操作条「中止」执行 git am --abort 并恢复工作区");
  }

  // 9) rebase --apply 冲突：同样写 rebase-apply，但有 rebasing 标记，仍归「变基中」
  {
    check(git_sh("checkout -b rb-apply main").code == 0, "创建 rb-apply 分支");
    write_file(repo / "app.cpp", "int v = 400;\nint k = 2;\n");
    git_sh("add app.cpp");
    git_sh("commit -m \"rb: rewrite v\"");
    check(git_sh("rebase --apply cp-source").code != 0, "布置 rebase --apply 冲突（git 回报非零）");
    check(fs::exists(repo / ".git" / "rebase-apply" / "rebasing"),
          "rebase --apply 会写 rebasing 标记以区别于 git am");
    ui::Workspace ws_rb(ui::resolve_theme("Quanta Light"));
    ws_rb.set_git_runner([](const std::string& cmd) { return platform::exec(cmd).out; });
    ws_rb.resize(1280, 860);
    ws_rb.set_metrics(8, 16, 20, 15);
    ws_rb.open_folder(repo.string());
    ws_rb.toggle_scm();
    PositionPainter::Entry rb_abort{};
    bool saw_rb_title = false;
    for (int i = 0; i < 2000; ++i) {
      ws_rb.poll_scm();
      PositionPainter pp_rb;
      ws_rb.draw(pp_rb);
      for (const auto& e : pp_rb.entries) {
        if (e.x >= 288.0) continue;
        if (e.text == "变基中") saw_rb_title = true;
        if (e.text == "中止") rb_abort = e;
      }
      if (saw_rb_title && !rb_abort.text.empty()) break;
      std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
    check(saw_rb_title, "rebase --apply 冲突时操作条显示变基中而不是打补丁中");
    if (!rb_abort.text.empty()) ws_rb.mouse_down(rb_abort.x + 4, rb_abort.baseline - 4, false);
    for (int i = 0; i < 2000; ++i) {
      ws_rb.poll_scm();
      if (!fs::exists(repo / ".git" / "rebase-apply")) break;
      std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
    check(!fs::exists(repo / ".git" / "rebase-apply") &&
              read_file(repo / "app.cpp") == "int v = 400;\nint k = 2;\n",
          "rebase --apply 的「中止」执行 rebase --abort 并恢复工作区");
  }
}

void test_log_reload_retained_no_ghost(const fs::path& root) {
  const fs::path f = root / "live-retained.log";
  std::string content;
  for (int i = 0; i < 120; ++i) content += "L" + std::to_string(i) + "\n";
  write_file(f, content);
  ui::Workspace ws(ui::resolve_theme("Quanta Light"));
  ws.set_smooth_scroll_default(false);
  cairo_surface_t* s_ret = cairo_image_surface_create(CAIRO_FORMAT_RGB24, 1280, 860);
  cairo_t* cr_ret = cairo_create(s_ret);
  cairo_surface_t* s_ref = cairo_image_surface_create(CAIRO_FORMAT_RGB24, 1280, 860);
  cairo_t* cr_ref = cairo_create(s_ref);
  // 第三个 surface 模拟真实窗口：按 FrameUpdate 做「窗口像素平移 + 脏矩形贴图」，和 X11 present 一致
  cairo_surface_t* s_win = cairo_image_surface_create(CAIRO_FORMAT_RGB24, 1280, 860);
  cairo_t* cr_win = cairo_create(s_win);
  cairo_set_source_rgb(cr_win, 0, 0, 0);
  cairo_paint(cr_win);
  ui::CairoPainter cp_ret(cr_ret, 1280, 860, 15);
  ws.set_metrics(cp_ret.advance(), cp_ret.advance_wide(), cp_ret.line_height(), cp_ret.ascent());
  ws.resize(1280, 860);
  ws.open_path(f.string());
  int first_bad = -1;
  int worst = 0;
  uint32_t rng = 0x12345u;
  auto next_rand = [&]() {
    rng = rng * 1664525u + 1013904223u;
    return rng >> 8;
  };
  for (int frame = 0; frame < 160; ++frame) {
    const int op = static_cast<int>(next_rand() % 4);
    if (op == 0 || op == 1) {
      content += "tail " + std::to_string(frame) + "\n";
      write_external(f, content);
      ws.force_disk_refresh();
      ws.disk_tick();
    } else if (op == 2) {
      ws.scroll_at(600, 400, static_cast<double>(static_cast<int>(next_rand() % 5) - 2), false);
    } else {
      // 轮转：截断重写为更短内容
      content = "rotated " + std::to_string(frame) + "\n";
      for (int k = 0; k < 20; ++k) content += "r" + std::to_string(k) + "\n";
      write_external(f, content);
      ws.force_disk_refresh();
      ws.disk_tick();
      ws.scroll_at(600, 400, 1.0, false);
    }
    ui::FrameUpdate upd;
    ws.draw_retained(cp_ret, upd);
    {
      // 模拟 X11 present：窗口上先按 scroll_dy 平移，再贴脏矩形；否则贴 bounds
      auto copy_rect = [&](const ui::Rect& r) {
        const int x = std::max(0, static_cast<int>(std::floor(r.x)));
        const int y = std::max(0, static_cast<int>(std::floor(r.y)));
        const int x1 = std::min(1280, static_cast<int>(std::ceil(r.right())));
        const int y1 = std::min(860, static_cast<int>(std::ceil(r.bottom())));
        if (x1 <= x || y1 <= y) return;
        cairo_surface_flush(s_ret);
        const int sr = cairo_image_surface_get_stride(s_ret);
        const unsigned char* src = cairo_image_surface_get_data(s_ret);
        cairo_surface_flush(s_win);
        const int wr = cairo_image_surface_get_stride(s_win);
        unsigned char* dst = cairo_image_surface_get_data(s_win);
        for (int yy = y; yy < y1; ++yy)
          std::memcpy(dst + static_cast<size_t>(yy) * wr + x * 4,
                      src + static_cast<size_t>(yy) * sr + x * 4,
                      static_cast<size_t>(x1 - x) * 4);
        cairo_surface_mark_dirty_rectangle(s_win, x, y, x1 - x, y1 - y);
      };
      if (upd.has_scroll && !upd.scroll_rect.empty() && !upd.dirty_rects.empty()) {
        const int sx = std::max(0, static_cast<int>(std::floor(upd.scroll_rect.x)));
        const int sy = std::max(0, static_cast<int>(std::floor(upd.scroll_rect.y)));
        const int sw = std::min(1280, static_cast<int>(std::ceil(upd.scroll_rect.right()))) - sx;
        const int sh = std::min(860, static_cast<int>(std::ceil(upd.scroll_rect.bottom()))) - sy;
        const int idy = static_cast<int>(std::lround(upd.scroll_dy));
        cairo_surface_flush(s_win);
        unsigned char* wd = cairo_image_surface_get_data(s_win);
        const int wr = cairo_image_surface_get_stride(s_win);
        if (sw > 0 && sh > std::abs(idy)) {
          if (idy < 0) {
            for (int yy = sy; yy < sy + sh + idy; ++yy)
              std::memmove(wd + static_cast<size_t>(yy) * wr + sx * 4,
                           wd + static_cast<size_t>(yy - idy) * wr + sx * 4,
                           static_cast<size_t>(sw) * 4);
          } else if (idy > 0) {
            for (int yy = sy + sh - 1; yy >= sy + idy; --yy)
              std::memmove(wd + static_cast<size_t>(yy) * wr + sx * 4,
                           wd + static_cast<size_t>(yy - idy) * wr + sx * 4,
                           static_cast<size_t>(sw) * 4);
          }
          cairo_surface_mark_dirty_rectangle(s_win, sx, sy, sw, sh);
        }
        for (const ui::Rect& dr : upd.dirty_rects) copy_rect(dr);
      } else {
        copy_rect(upd.bounds);
      }
    }
    {
      cairo_set_source_rgb(cr_ref, 0, 0, 0);
      cairo_paint(cr_ref);
      ui::CairoPainter ref(cr_ref, 1280, 860, 15);
      ws.draw(ref);
    }
    cairo_surface_flush(s_ret);
    cairo_surface_flush(s_ref);
    int st_r = 0, st_f = 0;
    const unsigned char* a = cairo_image_surface_get_data(s_ret);
    const unsigned char* b = cairo_image_surface_get_data(s_ref);
    st_r = cairo_image_surface_get_stride(s_ret);
    st_f = cairo_image_surface_get_stride(s_ref);
    int mism = 0;
    for (int y = 90; y < 600; ++y) {
      for (int x = 300; x < 1000; ++x) {
        const int oa = y * st_r + x * 4, ob = y * st_f + x * 4;
        const int d = std::abs((int)a[oa] - (int)b[ob]) + std::abs((int)a[oa + 1] - (int)b[ob + 1]) +
                      std::abs((int)a[oa + 2] - (int)b[ob + 2]);
        if (d > 6) ++mism;
      }
    }
    if (mism > 0 && first_bad < 0) first_bad = frame;
    worst = std::max(worst, mism);
    // 窗口 surface（增量合成）与离屏 surface 也必须一致，否则屏幕上就是旧字没擦掉的重影
    cairo_surface_flush(s_win);
    const unsigned char* wd = cairo_image_surface_get_data(s_win);
    const int wstr = cairo_image_surface_get_stride(s_win);
    int wmism = 0;
    for (int y = 90; y < 600; ++y) {
      for (int x = 300; x < 1000; ++x) {
        const int oa = y * st_r + x * 4, ob = y * wstr + x * 4;
        if (a[oa] != wd[ob] || a[oa + 1] != wd[ob + 1] || a[oa + 2] != wd[ob + 2]) ++wmism;
      }
    }
    if (wmism > 0 && first_bad < 0) first_bad = frame;
    worst = std::max(worst, wmism);
  }
  std::error_code ec;
  const fs::path dump_ret = root / "ghost_ret.raw";
  const fs::path dump_ref = root / "ghost_ref.raw";
  {
    cairo_surface_write_to_png(s_ret, ("build/agent/ghost_ret.png"));
    cairo_surface_write_to_png(s_ref, ("build/agent/ghost_ref.png"));
    cairo_surface_write_to_png(s_win, ("build/agent/ghost_win.png"));
  }
  (void)ec;
  (void)dump_ret;
  (void)dump_ref;
  check(worst == 0, "日志实时重载 + 滚动后保留绘制/窗口增量合成与整帧重绘逐像素一致");
  cairo_destroy(cr_ret);
  cairo_destroy(cr_ref);
  cairo_destroy(cr_win);
  cairo_surface_destroy(s_win);
  cairo_surface_destroy(s_ret);
  cairo_surface_destroy(s_ref);
}

void test_smooth_scroll_reload_no_ghost(const fs::path& root) {
  const fs::path f = root / "smooth-live.log";
  std::string content;
  for (int i = 0; i < 150; ++i) content += "S" + std::to_string(i) + "\n";
  write_file(f, content);
  ui::Workspace a(ui::resolve_theme("Quanta Light"));
  ui::Workspace b(ui::resolve_theme("Quanta Light"));
  a.set_smooth_scroll_default(true);
  b.set_smooth_scroll_default(true);
  cairo_surface_t* sa = cairo_image_surface_create(CAIRO_FORMAT_RGB24, 1280, 860);
  cairo_surface_t* sb = cairo_image_surface_create(CAIRO_FORMAT_RGB24, 1280, 860);
  cairo_t* cra = cairo_create(sa);
  cairo_t* crb = cairo_create(sb);
  ui::CairoPainter pa(cra, 1280, 860, 15);
  ui::CairoPainter pb(crb, 1280, 860, 15);
  for (ui::Workspace* w : {&a, &b}) {
    w->set_metrics(pa.advance(), pa.advance_wide(), pa.line_height(), pa.ascent());
    w->resize(1280, 860);
    w->open_path(f.string());
  }
  uint32_t rng = 0x9e3779b9u;
  auto next_rand = [&]() {
    rng = rng * 1664525u + 1013904223u;
    return rng >> 8;
  };
  int worst = 0;
  for (int frame = 0; frame < 200; ++frame) {
    const int op = static_cast<int>(next_rand() % 5);
    if (op <= 1) {
      const double delta = static_cast<double>(static_cast<int>(next_rand() % 7) - 3);
      a.scroll_at(600, 400, delta, false);
      b.scroll_at(600, 400, delta, false);
    } else if (op == 2) {
      content += "tail " + std::to_string(frame) + "\n";
      write_external(f, content);
      a.force_disk_refresh();
      b.force_disk_refresh();
      a.disk_tick();
      b.disk_tick();
    }
    a.set_anim_dt_ms(16.0);
    b.set_anim_dt_ms(16.0);
    ui::FrameUpdate upd;
    a.draw_retained(pa, upd);
    {
      ui::CairoPainter ref(crb, 1280, 860, 15);
      cairo_set_source_rgb(crb, 0, 0, 0);
      cairo_paint(crb);
      b.draw(ref);
    }
    cairo_surface_flush(sa);
    cairo_surface_flush(sb);
    const unsigned char* da = cairo_image_surface_get_data(sa);
    const unsigned char* db = cairo_image_surface_get_data(sb);
    const int stra = cairo_image_surface_get_stride(sa);
    const int strb = cairo_image_surface_get_stride(sb);
    int mism = 0;
    for (int y = 90; y < 600; ++y) {
      for (int x = 300; x < 1000; ++x) {
        const int oa = y * stra + x * 4, ob = y * strb + x * 4;
        if (da[oa] != db[ob] || da[oa + 1] != db[ob + 1] || da[oa + 2] != db[ob + 2]) ++mism;
      }
    }
    worst = std::max(worst, mism);
  }
  check(worst == 0, "平滑滚动 + 实时重载下保留绘制与整帧重绘逐像素一致（无重影）");
  cairo_destroy(cra);
  cairo_destroy(crb);
  cairo_surface_destroy(sa);
  cairo_surface_destroy(sb);
}

class TwoSlotTestBackend : public platform::RenderSurfaceBackend {
 public:
  const char* name() const override { return "two-slot-test"; }
  int max_slots() const override { return 2; }
  bool ensure_buffers(int w, int h, double) override {
    teardown_buffers();
    for (int i = 0; i < 2; ++i) {
      surfaces_[i] = cairo_image_surface_create(CAIRO_FORMAT_RGB24, w, h);
    }
    have_ = false;
    return true;
  }
  void teardown_buffers() override {
    for (cairo_surface_t*& s : surfaces_) {
      if (s) cairo_surface_destroy(s);
      s = nullptr;
    }
    have_ = false;
  }
  int acquire_back_slot(int front) override { return (front + 1) % 2; }
  cairo_surface_t* slot_surface(int idx) override { return surfaces_[idx]; }
  void present(int slot_idx, const ui::FrameUpdate&, uint64_t&, uint64_t&, ui::Rect&) override {
    front_ = slot_idx;
    have_ = true;
  }
  cairo_surface_t* front_surface() const { return have_ ? surfaces_[front_] : nullptr; }

 private:
  cairo_surface_t* surfaces_[2]{nullptr, nullptr};
  int front_ = 0;
  bool have_ = false;
};

void test_two_slot_swapchain_reload_no_ghost(const fs::path& root) {
  const fs::path f = root / "swapchain-live.log";
  std::string content;
  for (int i = 0; i < 150; ++i) content += "T" + std::to_string(i) + "\n";
  write_file(f, content);
  ui::Workspace a(ui::resolve_theme("Quanta Light"));
  ui::Workspace b(ui::resolve_theme("Quanta Light"));
  a.set_smooth_scroll_default(false);
  b.set_smooth_scroll_default(false);
  platform::SurfaceHost host;
  host.set_backend(std::make_unique<TwoSlotTestBackend>());
  bool recreated = false;
  check(host.ensure_device(&a, 1280, 860, 1.0, recreated) && host.painter(),
        "双槽测试后端初始化成功");
  ui::CairoPainter* pa = host.painter();
  b.set_metrics(pa->advance(), pa->advance_wide(), pa->line_height(), pa->ascent());
  b.resize(1280, 860);
  a.open_path(f.string());
  b.open_path(f.string());
  cairo_surface_t* sb = cairo_image_surface_create(CAIRO_FORMAT_RGB24, 1280, 860);
  cairo_t* crb = cairo_create(sb);
  uint32_t rng = 0xabcdef01u;
  auto next_rand = [&]() {
    rng = rng * 1664525u + 1013904223u;
    return rng >> 8;
  };
  int worst = 0;
  for (int frame = 0; frame < 160; ++frame) {
    const int op = static_cast<int>(next_rand() % 5);
    if (op <= 1) {
      const double delta = static_cast<double>(static_cast<int>(next_rand() % 5) - 2);
      a.scroll_at(600, 400, delta, false);
      b.scroll_at(600, 400, delta, false);
    } else if (op == 2) {
      content += "tail " + std::to_string(frame) + "\n";
      write_external(f, content);
      a.force_disk_refresh();
      b.force_disk_refresh();
      a.disk_tick();
      b.disk_tick();
    } else if (op == 3) {
      a.mouse_move(120.0 + static_cast<double>(frame % 7), 300.0);
      b.mouse_move(120.0 + static_cast<double>(frame % 7), 300.0);
    }
    bool presented = false;
    host.render_and_present(a, 1280, 860, 1.0, presented);
    {
      cairo_set_source_rgb(crb, 0, 0, 0);
      cairo_paint(crb);
      ui::CairoPainter ref(crb, 1280, 860, 15);
      b.draw(ref);
    }
    auto* be = static_cast<TwoSlotTestBackend*>(host.backend());
    cairo_surface_t* front = be->front_surface();
    if (!front) continue;
    cairo_surface_flush(front);
    cairo_surface_flush(sb);
    const unsigned char* da = cairo_image_surface_get_data(front);
    const unsigned char* db = cairo_image_surface_get_data(sb);
    const int stra = cairo_image_surface_get_stride(front);
    const int strb = cairo_image_surface_get_stride(sb);
    int mism = 0;
    for (int y = 90; y < 600; ++y) {
      for (int x = 300; x < 1000; ++x) {
        const int oa = y * stra + x * 4, ob = y * strb + x * 4;
        if (da[oa] != db[ob] || da[oa + 1] != db[ob + 1] || da[oa + 2] != db[ob + 2]) ++mism;
      }
    }
    worst = std::max(worst, mism);
  }
  check(worst == 0, "双槽交换链 + 实时重载/滚动/悬停后落屏槽位与整帧重绘逐像素一致（无重影）");
  cairo_destroy(crb);
  cairo_surface_destroy(sb);
}

void test_x11_scroll_and_retained_invariants(const fs::path& root) {
  const fs::path dir = root / "x11-scroll-inv";
  std::error_code ec;
  fs::create_directories(dir, ec);
  const fs::path file = dir / "scroll.cpp";
  {
    std::ofstream out(file);
    for (int i = 0; i < 200; ++i) {
      out << "int row_" << i << " = " << i << ";\n";
    }
  }

  ui::Workspace ws(ui::resolve_theme("Quanta Light"));
  ws.set_smooth_scroll_default(false);
  ws.open_folder(dir.string());
  ws.open_or_focus(file.string());

  cairo_surface_t* surf = cairo_image_surface_create(CAIRO_FORMAT_RGB24, 1280, 860);
  cairo_t* cr = cairo_create(surf);
  ui::CairoPainter cp(cr, 1280, 860, 15);
  ws.set_metrics(cp.advance(), cp.advance_wide(), cp.line_height(), cp.ascent());
  ws.resize(1280, 860);

  platform::HostServices svc;
  platform::pump_workspace_runtime(ws, svc);

  ui::Rect dmg;
  check(ws.draw_retained(cp, dmg) && !dmg.empty(), "首帧 draw_retained 正常绘制整窗");
  dmg = ui::Rect{};
  check(!ws.draw_retained(cp, dmg) && dmg.empty(),
        "状态未变化时 draw_retained 严格短路（零绘制零提交）");

  // 已经在第 0 行继续向上滚轮：不应触发重绘或整窗 blit。
  ws.scroll_at(600, 300, -3, false);
  dmg = ui::Rect{};
  check(!ws.draw_retained(cp, dmg) && dmg.empty(),
        "第 0 行边界继续向上滚轮不触发冗余重绘");

  // 开平滑滚动后，pump_workspace_runtime 在 animating() 期间不得重置 full_repaint_。
  ws.set_smooth_scroll_default(true);
  ws.draw_retained(cp, dmg);
  ws.scroll_at(600, 300, 3, false);
  check(ws.animating(), "开启平滑滚动后滚轮进入动画态");
  const bool pump_dirty = platform::pump_workspace_runtime(ws, svc);
  check(pump_dirty && !ws.needs_full_repaint(),
        "pump_workspace_runtime 在 animating 期间不污染 full_repaint_");
  dmg = ui::Rect{};
  check(ws.draw_retained(cp, dmg) && dmg.w < 1280.0,
        "动画帧仅局部重绘编辑区而不退化为整窗重绘");
  ws.set_ime_preedit("", 0);
  check(!ws.needs_full_repaint(),
        "空态重复 set_ime_preedit(\"\", 0) 不得置位 full_repaint_（防止 text-input-v3 死循环）");
  ws.set_ime_preedit("ni", 2);
  check(ws.needs_full_repaint(), "实际组字变化必须置位 full_repaint_");
  ws.draw_retained(cp, dmg);
  ws.set_ime_preedit("", 0);
  check(ws.needs_full_repaint(), "清空非空组字必须置位 full_repaint_");

  // 悬停无变化（侧栏同处/空处、顶栏空白、右侧边缘）不得触发重绘或整窗 blit；
  // 真实切换悬停目标（如菜单标题/活动栏图标）仍需精确局部重绘。
  {
    ui::Workspace mws(ui::resolve_theme("Quanta Light"));
    mws.set_smooth_scroll_default(false);
    mws.open_folder(dir.string());
    mws.open_or_focus(file.string());
    cairo_surface_t* ms = cairo_image_surface_create(CAIRO_FORMAT_RGB24, 1280, 860);
    cairo_t* mcr = cairo_create(ms);
    ui::CairoPainter mcp(mcr, 1280, 860, 15);
    mws.set_metrics(mcp.advance(), mcp.advance_wide(), mcp.line_height(), mcp.ascent());
    mws.resize(1280, 860);
    ui::FrameUpdate mupd;
    check(mws.draw_retained(mcp, mupd), "mouse_move 回归测试首帧绘制成功");

    mws.mouse_move(120, 700);
    (void)mws.take_move_redraw();
    mws.draw_retained(mcp, mupd);
    mws.mouse_move(125, 702);
    check(!mws.take_move_redraw() && !mws.draw_retained(mcp, mupd),
          "侧栏空白处移动鼠标不触发冗余重绘");

    mws.mouse_move(1100, 15);
    (void)mws.take_move_redraw();
    mws.draw_retained(mcp, mupd);
    mws.mouse_move(1110, 16);
    check(!mws.take_move_redraw() && !mws.draw_retained(mcp, mupd),
          "菜单栏右侧空白处移动鼠标不触发冗余重绘");

    mws.mouse_move(1275, 400);
    (void)mws.take_move_redraw();
    mws.draw_retained(mcp, mupd);
    mws.mouse_move(1276, 420);
    check(!mws.take_move_redraw() && !mws.draw_retained(mcp, mupd),
          "编辑区右边缘移动鼠标不触发冗余重绘");

    mws.mouse_move(30, 15);
    check(mws.take_move_redraw() && mws.draw_retained(mcp, mupd),
          "移入菜单栏标题正常触发悬停重绘");
    check(mupd.bounds.h <= 40.0, "菜单栏标题悬停仅局部重绘顶部菜单栏");
    mws.mouse_move(31, 15);
    check(!mws.take_move_redraw() && !mws.draw_retained(mcp, mupd),
          "同一菜单栏标题内微移不再重复重绘");

    // 先落到活动栏图标 0（清掉菜单栏标题悬停），再切到图标 1，必须仅局部重绘活动栏窄条。
    mws.mouse_move(24, 52);
    (void)mws.take_move_redraw();
    mws.draw_retained(mcp, mupd);
    mws.mouse_move(24, 100);
    const bool act_moved = mws.take_move_redraw();
    const bool act_drew = mws.draw_retained(mcp, mupd);
    check(act_moved && act_drew && mupd.bounds.w <= 60.0,
          "活动栏图标切换仅触发窄条局部重绘而不退化为整窗");

    // 不支持的二进制文件：双击/打开时不得新建空白编辑标签，而是弹出提示框。
    {
      const fs::path bin_dir = dir.parent_path() / "quanta-bin-pdf-test";
      std::error_code bec;
      fs::remove_all(bin_dir, bec);
      fs::create_directories(bin_dir);
      const fs::path bin_file = bin_dir / "data.sqlite";
      {
        std::ofstream out(bin_file, std::ios::binary);
        const char hdr[] = "SQLite format 3\0binarypayload";
        out.write(hdr, sizeof(hdr) - 1);
      }
      const fs::path pdf_file = bin_dir / "paper.pdf";
      {
        std::ofstream out(pdf_file, std::ios::binary);
        out << "%PDF-1.4\n%%EOF\n";
      }
      ui::Workspace bws(ui::resolve_theme("Quanta Light"));
      bws.set_metrics(mcp.advance(), mcp.advance_wide(), mcp.line_height(), mcp.ascent());
      bws.resize(1280, 860);
      bws.open_folder(bin_dir.string());
      bws.open_or_focus(bin_file.string(), false);
      check(bws.tab_count() == 0, "打开二进制文件不得新建空白可编辑标签页");
      ui::KeyEvent esc;
      esc.key = ui::Key::Escape;
      bws.key(esc);

      struct FakePdfDoc final : core::PdfDocument {
        int page_count() const override { return 2; }
        core::PdfPageSize page_size(int) const override { return {612.0, 792.0}; }
        bool render_page(int, double, std::vector<unsigned char>& argb32, int& ow,
                         int& oh) const override {
          ow = 64;
          oh = 82;
          argb32.assign(static_cast<size_t>(ow * oh * 4), 255);
          return true;
        }
      };
      bws.set_pdf_loader([](const std::string&) { return std::make_unique<FakePdfDoc>(); });
      bws.open_or_focus(pdf_file.string(), false);
      check(bws.tab_count() == 1, "打开 PDF 文件创建只读 PDF 标签页");
      bws.draw(mcp);

      struct SlowPdfDoc final : core::PdfDocument {
        mutable std::atomic<int> calls{0};
        mutable std::atomic<bool> saw_page0{false};
        int page_count() const override { return 4; }
        core::PdfPageSize page_size(int) const override { return {612.0, 792.0}; }
        bool render_page(int idx, double, std::vector<unsigned char>& argb32, int& ow,
                         int& oh) const override {
          ++calls;
          if (idx == 0) saw_page0.store(true);
          std::this_thread::sleep_for(std::chrono::milliseconds(60));
          ow = 64;
          oh = 82;
          argb32.assign(static_cast<size_t>(ow * oh * 4), 255);
          // 写入可识别的纯蓝像素，便于断言后台完成后确实把页面贴到了画布上。
          for (int i = 0; i < ow * oh; ++i) {
            argb32[static_cast<size_t>(i * 4 + 0)] = 220;
            argb32[static_cast<size_t>(i * 4 + 1)] = 40;
            argb32[static_cast<size_t>(i * 4 + 2)] = 20;
            argb32[static_cast<size_t>(i * 4 + 3)] = 255;
          }
          return true;
        }
      };
      {
        auto slow_ptr = std::make_shared<SlowPdfDoc>();
        ui::Workspace pws(ui::resolve_theme("Quanta Light"));
        pws.set_metrics(mcp.advance(), mcp.advance_wide(), mcp.line_height(), mcp.ascent());
        pws.resize(1280, 860);
        pws.open_folder(bin_dir.string());
        struct SlowProxy final : core::PdfDocument {
          explicit SlowProxy(std::shared_ptr<SlowPdfDoc> p) : p_(std::move(p)) {}
          int page_count() const override { return p_->page_count(); }
          core::PdfPageSize page_size(int i) const override { return p_->page_size(i); }
          bool render_page(int i, double s, std::vector<unsigned char>& b, int& w,
                           int& h) const override {
            return p_->render_page(i, s, b, w, h);
          }
          std::shared_ptr<SlowPdfDoc> p_;
        };
        pws.set_pdf_loader(
            [slow_ptr](const std::string&) { return std::make_unique<SlowProxy>(slow_ptr); });
        pws.open_or_focus(pdf_file.string(), false);
        ui::FrameUpdate upd;
        const auto t0 = std::chrono::steady_clock::now();
        pws.draw_retained(mcp, upd);
        const double first_ms =
            std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0)
                .count();
        check(first_ms < 40.0, "PDF 首次绘制不得被冷页光栅化同步阻塞");
        check(pws.animating(), "PDF 后台渲染/预渲染进行中应保持 animating=true 以唤醒刷新");
        // 等待后台线程完成可见页与 ±2 预渲染页并触发回绘。
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(3);
        while (pws.animating() && std::chrono::steady_clock::now() < deadline) {
          std::this_thread::sleep_for(std::chrono::milliseconds(10));
          pws.draw_retained(mcp, upd);
        }
        check(slow_ptr->saw_page0.load(), "PDF 后台线程完成第 1 页光栅化");
        check(slow_ptr->calls.load() >= 2, "PDF 后台线程预渲染相邻页面");
        pws.draw_retained(mcp, upd);
        cairo_surface_flush(ms);
        const unsigned char* px = cairo_image_surface_get_data(ms);
        const int stride = cairo_image_surface_get_stride(ms);
        const unsigned char* sample = px + 400 * stride + 700 * 4;
        check(sample[0] > 180 && sample[2] < 80, "PDF 后台页渲染完成后主画布已贴出真实像素");
        check(!pws.needs_highlight(), "PDF 标签页空闲时不得因占位 EditorView 持续触发 needs_highlight");
        check(!pws.draw_retained(mcp, upd), "PDF 标签页后台渲染完毕静止后不得继续触发空闲重绘");
        // 滚轮滚动不应触发整窗重绘，且必须走 scroll_blit 增量搬运通道。
        pws.scroll_at(700, 400, 8.0, false, false);
        pws.set_anim_dt_ms(6.25);
        pws.draw_retained(mcp, upd);
        check(upd.has_scroll, "PDF 滚动帧必须走 scroll_blit 增量搬运");
        check(upd.bounds.x > 0.0, "PDF 滚动帧脏区不得扩散为整窗重绘");
      }
      {
        const core::PdfLoader plat_loader = platform::make_platform_pdf_loader();
#if defined(__APPLE__) || defined(_WIN32)
        check(static_cast<bool>(plat_loader), "macOS/Windows 已启用零依赖原生 PDF 加载器");
#endif
        if (plat_loader) {
          check(plat_loader("not a pdf") == nullptr, "平台 PDF 加载器拒绝非法字节流");
          auto build_two_page_pdf = []() {
            std::string s = "%PDF-1.4\n";
            std::vector<size_t> offs(7, 0);
            auto add_obj = [&](int id, const std::string& body) {
              offs[static_cast<size_t>(id)] = s.size();
              s += std::to_string(id) + " 0 obj\n" + body + "\nendobj\n";
            };
            add_obj(1, "<</Type/Catalog/Pages 2 0 R>>");
            add_obj(2, "<</Type/Pages/Count 2/Kids[3 0 R 5 0 R]>>");
            add_obj(3, "<</Type/Page/Parent 2 0 R/MediaBox[0 0 200 100]/Contents 4 0 R>>");
            const std::string c0 = "1 0 0 rg 10 10 180 80 re f\n";
            add_obj(4, "<</Length " + std::to_string(c0.size()) + ">>\nstream\n" + c0 +
                           "endstream");
            add_obj(5, "<</Type/Page/Parent 2 0 R/MediaBox[0 0 100 200]/Contents 6 0 R>>");
            const std::string c1 = "0 1 0 rg 10 10 80 180 re f\n";
            add_obj(6, "<</Length " + std::to_string(c1.size()) + ">>\nstream\n" + c1 +
                           "endstream");
            const size_t xref_off = s.size();
            s += "xref\n0 7\n0000000000 65535 f \n";
            for (int id = 1; id <= 6; ++id) {
              char line[32];
              std::snprintf(line, sizeof(line), "%010zu 00000 n \n",
                            offs[static_cast<size_t>(id)]);
              s += line;
            }
            s += "trailer\n<</Size 7/Root 1 0 R>>\nstartxref\n" + std::to_string(xref_off) +
                 "\n%%EOF\n";
            return s;
          };
          std::unique_ptr<core::PdfDocument> real_pdf = plat_loader(build_two_page_pdf());
          check(real_pdf != nullptr && real_pdf->page_count() == 2,
                "平台 PDF 加载器正确解析双页内存 PDF");
          if (real_pdf && real_pdf->page_count() == 2) {
            const core::PdfPageSize s0 = real_pdf->page_size(0);
            const core::PdfPageSize s1 = real_pdf->page_size(1);
            check(std::abs(s0.width_pt - 200.0) < 1.0 && std::abs(s0.height_pt - 100.0) < 1.0 &&
                      std::abs(s1.width_pt - 100.0) < 1.0 && std::abs(s1.height_pt - 200.0) < 1.0,
                  "平台 PDF 页尺寸与 72 DPI 点单位一致（含 Windows DIP 换算）");
            std::vector<unsigned char> p0;
            int w0 = 0, h0 = 0;
            const bool r0 = real_pdf->render_page(0, 2.0, p0, w0, h0);
            check(r0 && w0 == 400 && h0 == 200 && p0.size() == 400u * 200u * 4u,
                  "平台 PDF 2x 缩放光栅化尺寸精确匹配 400x200");
            if (r0 && w0 == 400 && h0 == 200) {
              const size_t mid0 = (100u * 400u + 200u) * 4u;
              check(p0[0] == 255 && p0[1] == 255 && p0[2] == 255 && p0[3] == 255 &&
                        p0[mid0 + 0] < 30 && p0[mid0 + 1] < 30 && p0[mid0 + 2] > 220 &&
                        p0[mid0 + 3] == 255,
                    "平台 PDF 输出预乘 BGRA 白底与红色前景像素准确");
            }
            std::vector<unsigned char> p1;
            int w1 = 0, h1 = 0;
            bool r1 = false;
            std::thread bg_pdf([&] { r1 = real_pdf->render_page(1, 2.0, p1, w1, h1); });
            bg_pdf.join();
            check(r1 && w1 == 200 && h1 == 400, "平台 PDF 跨后台线程光栅化第二页成功");
            if (r1 && w1 == 200 && h1 == 400) {
              const size_t mid1 = (200u * 200u + 100u) * 4u;
              check(p1[mid1 + 0] < 30 && p1[mid1 + 1] > 220 && p1[mid1 + 2] < 30 &&
                        p1[mid1 + 3] == 255,
                    "平台 PDF 第二页绿色前景像素准确");
            }
          }
        }
      }
      fs::remove_all(bin_dir, bec);
    }

    cairo_destroy(mcr);
    cairo_surface_destroy(ms);
  }

  cairo_destroy(cr);
  cairo_surface_destroy(surf);

#if !defined(_WIN32) && !defined(__APPLE__)
  // X11 事件白名单分类契约：滚轮松手/同尺寸 ConfigureNotify/NoExpose 一律不置脏。
  const auto d_press =
      platform::classify_x11_dirty_event(ButtonPress, Button5, false, false, false, false);
  const auto d_wheel_rel5 =
      platform::classify_x11_dirty_event(ButtonRelease, Button5, false, false, false, false);
  const auto d_wheel_rel4 =
      platform::classify_x11_dirty_event(ButtonRelease, Button4, false, false, false, false);
  const auto d_left_rel =
      platform::classify_x11_dirty_event(ButtonRelease, Button1, false, false, false, false);
  const auto d_cfg_same =
      platform::classify_x11_dirty_event(ConfigureNotify, 0, false, false, false, false);
  const auto d_cfg_diff =
      platform::classify_x11_dirty_event(ConfigureNotify, 0, true, false, false, false);
  const auto d_noexp =
      platform::classify_x11_dirty_event(NoExpose, 0, false, false, false, false);
  const auto d_mot_idle =
      platform::classify_x11_dirty_event(MotionNotify, 0, false, false, false, false);
  check(d_press.dirty && d_press.interactive, "X11 ButtonPress(Button5) 触发交互帧");
  check(!d_wheel_rel5.dirty && !d_wheel_rel4.dirty,
        "X11 滚轮 ButtonRelease(Button4/5) 不触发冗余渲染");
  check(d_left_rel.dirty && d_left_rel.interactive, "X11 左键 ButtonRelease(Button1) 正常触发");
  check(!d_cfg_same.dirty && d_cfg_diff.dirty,
        "X11 同尺寸 ConfigureNotify 不置脏，尺寸变化才置脏");
  check(!d_noexp.dirty && !d_mot_idle.dirty,
        "X11 NoExpose 与未触发悬停的 MotionNotify 不置脏");

  // 真实 X11 Surface / Presenter 端到端测试（DISPLAY 可用或 xvfb-run 下执行）。
  if (Display* dpy = XOpenDisplay(nullptr)) {
    const int scr = DefaultScreen(dpy);
    Window win = XCreateSimpleWindow(dpy, RootWindow(dpy, scr), 0, 0, 1280, 860, 0,
                                     BlackPixel(dpy, scr), WhitePixel(dpy, scr));
    ui::Workspace xws(ui::resolve_theme("Quanta Light"));
    xws.open_folder(dir.string());
    xws.open_or_focus(file.string());
    // 模拟在打开工作区后才检测到 VNC / 禁用平滑滚动的真实启动顺序。
    xws.set_smooth_scroll_default(false);
    platform::X11SurfacePresenter pres;
    pres.make_device(dpy, win, xws, 1280, 860);

    core::FramePacer pacer;
    auto now = std::chrono::steady_clock::now();
    check(pres.render(xws), "X11SurfacePresenter 首帧渲染成功");
    pacer.mark_presented(now);

    const uint64_t before_blits = pres.blit_count();
    // 模拟 1 次滚轮 Press + Release 依次经过白名单、pump 与 FramePacer。
    bool dirty = false;
    bool interactive = false;
    {
      const auto dp =
          platform::classify_x11_dirty_event(ButtonPress, Button5, false, false, false, false);
      xws.scroll_at(600, 300, 3, false);
      if (dp.dirty) dirty = true;
      if (dp.interactive) interactive = true;
      if (platform::pump_workspace_runtime(xws, svc)) dirty = true;
      const auto dec = pacer.evaluate(dirty, interactive, xws.has_render_hold(), xws.animating(),
                                      now + std::chrono::milliseconds(1));
      if (dec.draw_now) {
        pres.render(xws);
        pacer.mark_presented(now + std::chrono::milliseconds(1));
      }
    }
    check(pres.blit_count() == before_blits + 1 && pres.last_blit_rect().w < 1280.0,
          "X11 单次滚轮 Press 仅触发 1 次局部 editor_pane blit");

    // 紧接着到达滚轮 ButtonRelease(Button5) 与空 pump，不得再增加任何 blit。
    dirty = false;
    interactive = false;
    {
      const auto dr =
          platform::classify_x11_dirty_event(ButtonRelease, Button5, false, false, false, false);
      if (dr.dirty) dirty = true;
      if (dr.interactive) interactive = true;
      if (platform::pump_workspace_runtime(xws, svc)) dirty = true;
      const auto dec = pacer.evaluate(dirty, interactive, xws.has_render_hold(), xws.animating(),
                                      now + std::chrono::milliseconds(38));
      if (dec.draw_now) pres.render(xws);
    }
    check(pres.blit_count() == before_blits + 1,
          "X11 滚轮 Release 与后续空闲 pump 不再产生第 2 次 blit");

    // 跨后端局部脏矩形契约：同时改动顶部菜单栏与左侧活动栏两块互不相连区域时，
    // ShmPresentBackend 与 RemoteCopyPresentBackend 都必须逐块提交 dirty_rects 而非外接框整窗像素。
    {
      ui::FrameUpdate disj;
      disj.bounds = ui::Rect{0, 0, 1280, 860};
      disj.dirty_rects.push_back(ui::Rect{0, 0, 1280, 30});
      disj.dirty_rects.push_back(ui::Rect{0, 30, 48, 804});
      uint64_t bc = 0, up = 0;
      ui::Rect lr;
      auto shm_b = platform::create_x11_shm_backend();
      cairo_surface_t* sh_s = nullptr;
      if (shm_b && shm_b->create(dpy, win, 1280, 860, sh_s)) {
        shm_b->present(dpy, win, disj, 1.0, bc, up, lr);
        check(bc == 1 && up == 1280ULL * 30ULL + 48ULL * 804ULL,
              "ShmPresentBackend 按 dirty_rects 分块提交而不上传外接框整窗像素");

        // 含 has_scroll 的帧：未整窗初始化前提交完整 bounds；初始化后走 XCopyArea + 仅上传 dirty_rects。
        ui::FrameUpdate scr;
        scr.bounds = ui::Rect{240, 86, 800, 600};
        scr.has_scroll = true;
        scr.scroll_rect = ui::Rect{240, 86, 780, 600};
        scr.scroll_dy = -40;
        scr.dirty_rects.push_back(ui::Rect{240, 646, 780, 40});
        bc = 0;
        up = 0;
        shm_b->present(dpy, win, scr, 1.0, bc, up, lr);
        check(bc == 1 && up == 800ULL * 600ULL,
              "ShmPresentBackend 未整窗初始化时 has_scroll 提交完整 bounds");
        shm_b->blit_rect(dpy, win, 0, 0, 1280, 860, bc, up, lr);
        bc = 0;
        up = 0;
        shm_b->present(dpy, win, scr, 1.0, bc, up, lr);
        check(bc == 1 && up == 780ULL * 40ULL,
              "ShmPresentBackend 整窗初始化后 has_scroll 走 XCopyArea 且仅上传 dirty_rects");
        check(platform::refresh_hz_to_interval_us(160.0, true) == 6250 &&
                  platform::refresh_hz_to_interval_us(60.0, true) == 16667 &&
                  platform::refresh_hz_to_interval_us(160.0, false) == 16000,
              "refresh_hz_to_interval_us 动态换算 SHM 帧周期并保护非 SHM 下限");

        shm_b->destroy(dpy);
        if (sh_s) cairo_surface_destroy(sh_s);
      }
      auto copy_b = platform::create_x11_remote_copy_backend();
      cairo_surface_t* cp_s = nullptr;
      bc = 0;
      up = 0;
      if (copy_b && copy_b->create(dpy, win, 1280, 860, cp_s)) {
        // 首帧初始化整窗，第二帧验证脏矩形上传量精确等于两块之和。
        ui::FrameUpdate init_u;
        init_u.bounds = ui::Rect{0, 0, 1280, 860};
        copy_b->present(dpy, win, init_u, 1.0, bc, up, lr);
        bc = 0;
        up = 0;
        copy_b->present(dpy, win, disj, 1.0, bc, up, lr);
        check(bc == 1 && up == 1280ULL * 30ULL + 48ULL * 804ULL,
              "RemoteCopyPresentBackend 按 dirty_rects 分块提交而不上传外接框整窗像素");
        copy_b->destroy(dpy);
        if (cp_s) cairo_surface_destroy(cp_s);
      }
    }

    pres.teardown_device();
    pres.release_gc();
    XDestroyWindow(dpy, win);
    XCloseDisplay(dpy);
  }

  // 可插拔 RemoteCopyPresentBackend（VNC/CopyRect 后端）：验证滚轮单帧像素上传量 < 25% editor_pane，
  // 且 FrameUpdate（scroll_rect + dirty_rects）在整区重绘基准下 100% 像素等价。
  {
    ui::Workspace vws(ui::resolve_theme("Quanta Light"));
    vws.set_smooth_scroll_default(false);
    vws.open_folder(dir.string());
    vws.open_or_focus(file.string());

    cairo_surface_t* s_inc = cairo_image_surface_create(CAIRO_FORMAT_RGB24, 1280, 860);
    cairo_t* cr_inc = cairo_create(s_inc);
    ui::CairoPainter cp_inc(cr_inc, 1280, 860, 15);
    vws.set_metrics(cp_inc.advance(), cp_inc.advance_wide(), cp_inc.line_height(),
                    cp_inc.ascent());
    vws.resize(1280, 860);
    ui::FrameUpdate upd0;
    vws.draw_retained(cp_inc, upd0);

    vws.scroll_at(600, 300, 3, false);
    ui::FrameUpdate upd1;
    check(vws.draw_retained(cp_inc, upd1) && upd1.has_scroll && !upd1.dirty_rects.empty(),
          "RemoteCopy FrameUpdate 上报精确平移区域与增量脏矩形");
    uint64_t dirty_area = 0;
    for (const ui::Rect& dr : upd1.dirty_rects) {
      dirty_area += static_cast<uint64_t>(std::max(0.0, dr.w) * std::max(0.0, dr.h));
    }
    const uint64_t pane_area =
        static_cast<uint64_t>(std::max(1.0, upd1.bounds.w * upd1.bounds.h));
    check(dirty_area * 4 < pane_area,
          "RemoteCopy 单次滚轮增量脏矩形面积低于编辑器区域 25%");

    // 对照整窗重绘（allow_scroll_blit=false）验证零像素误差
    cairo_surface_t* s_ref = cairo_image_surface_create(CAIRO_FORMAT_RGB24, 1280, 860);
    cairo_t* cr_ref = cairo_create(s_ref);
    ui::CairoPainter cp_ref(cr_ref, 1280, 860, 15);
    vws.invalidate_all();
    ui::FrameUpdate upd_ref;
    vws.draw_retained(cp_ref, upd_ref);
    cairo_surface_flush(s_inc);
    cairo_surface_flush(s_ref);
    const unsigned char* p_inc = cairo_image_surface_get_data(s_inc);
    const unsigned char* p_ref = cairo_image_surface_get_data(s_ref);
    const int stride = cairo_image_surface_get_stride(s_inc);
    int diff_px = 0;
    for (int y = 0; y < 860; ++y) {
      if (std::memcmp(p_inc + y * stride, p_ref + y * stride, 1280 * 4) != 0) ++diff_px;
    }
    check(diff_px == 0, "FrameUpdate 增量滚动输出与全量重绘像素 100% 一致");

    cairo_destroy(cr_ref);
    cairo_surface_destroy(s_ref);
    cairo_destroy(cr_inc);
    cairo_surface_destroy(s_inc);

    if (Display* dpy = XOpenDisplay(nullptr)) {
      const int scr = DefaultScreen(dpy);
      Window win = XCreateSimpleWindow(dpy, RootWindow(dpy, scr), 0, 0, 1280, 860, 0,
                                       BlackPixel(dpy, scr), WhitePixel(dpy, scr));
      ui::Workspace xws(ui::resolve_theme("Quanta Light"));
      xws.open_folder(dir.string());
      xws.open_or_focus(file.string());
      xws.set_smooth_scroll_default(false);

      platform::X11SurfacePresenter pres;
      pres.set_backend_factory([](Display*) { return platform::create_x11_remote_copy_backend(); });
      pres.make_device(dpy, win, xws, 1280, 860);
      check(std::strcmp(pres.backend_name(), "copy") == 0,
            "可插拔 X11SurfacePresenter 成功挂载 RemoteCopyPresentBackend");
      check(pres.render(xws), "RemoteCopyPresentBackend 首帧上传成功");
      const uint64_t base_px = pres.upload_pixels();
      xws.scroll_at(600, 300, 3, false);
      check(pres.render(xws), "RemoteCopyPresentBackend 单次滚轮提交成功");
      const uint64_t delta_px = pres.upload_pixels() - base_px;
      check(delta_px > 0 && delta_px < 1280ULL * 860ULL / 4,
            "RemoteCopyPresentBackend 通过 XCopyArea + 最小脏带大幅压低单次滚动上传像素量");

      // 原生设备缩放（1.5x）验证：1920x1290 物理窗口映射为 1280x860 逻辑坐标，
      // 滚轮局部增量上传像素按物理倍率放大后仍严格低于全屏大小。
      pres.make_device(dpy, win, xws, 1920, 1290, 1.5);
      check(pres.pixel_width() == 1920 && pres.pixel_height() == 1290 &&
                pres.width() == 1280 && pres.height() == 860 &&
                std::abs(pres.scale() - 1.5) < 1e-4,
            "X11SurfacePresenter 原生 1.5x 缩放正确换算物理与逻辑尺寸");
      check(pres.render(xws), "X11SurfacePresenter 1.5x 缩放首帧渲染成功");
      const uint64_t sc_base = pres.upload_pixels();
      xws.scroll_at(600, 300, 3, false);
      check(pres.render(xws), "X11SurfacePresenter 1.5x 缩放增量滚动成功");
      const uint64_t sc_delta = pres.upload_pixels() - sc_base;
      check(sc_delta > 0 && sc_delta < 1920ULL * 1290ULL / 4,
            "X11SurfacePresenter 1.5x 缩放按物理像素夹紧局部脏带");

      pres.teardown_device();
      XDestroyWindow(dpy, win);
      XCloseDisplay(dpy);
    }
    check(std::abs(platform::resolve_x11_scale(nullptr, 1.75) - 1.75) < 1e-4,
          "显式配置 ui_scale 覆盖默认 1.0");
  }
  {
    TempDir sc_dir;
    const char* prev_xdg = std::getenv("XDG_CONFIG_HOME");
    const std::string saved_xdg = prev_xdg ? prev_xdg : "";
    const std::string tmp_xdg = (sc_dir.path / "cfg").string();
    set_env("XDG_CONFIG_HOME", tmp_xdg.c_str());
    const fs::path proj_a = sc_dir.path / "proj_a";
    const fs::path proj_b = sc_dir.path / "proj_b";
    fs::create_directories(proj_a);
    fs::create_directories(proj_b);
    write_file(proj_b / ".quanta" / "settings.json", "{\"ui_scale\": 2.0}\n");
    int ui_scale_cb = 0;
    {
      ui::Workspace ws_sc(ui::resolve_theme("Quanta Light"));
      ws_sc.set_metrics(8, 16, 20, 15);
      ws_sc.resize(1280, 860);
      ws_sc.on_ui_scale = [&] { ++ui_scale_cb; };
      ws_sc.open_folder(proj_a.string());
      ws_sc.set_ui_scale(1.5);
      check(std::abs(ws_sc.ui_scale_setting() - 1.5) < 1e-4 && ui_scale_cb == 1,
            "Workspace::set_ui_scale 更新配置并立即触发缩放重建回调");
    }
    {
      ui::Workspace ws_sc2(ui::resolve_theme("Quanta Light"));
      ws_sc2.set_metrics(8, 16, 20, 15);
      ws_sc2.resize(1280, 860);
      ws_sc2.open_folder(proj_b.string());
      check(std::abs(ws_sc2.ui_scale_setting() - 1.5) < 1e-4,
            "ui_scale 从全局 state.json 继承且不被单工程 .quanta/settings.json 覆盖");
    }
    set_env("XDG_CONFIG_HOME", saved_xdg.c_str());
  }

  // 可插拔 GlyphSink 与 X11DisplayCaps 解耦策略回归：
  // 1) 参数化 QuantizedSubpixelGlyphSink（含 4 级 / 5 级）可独立注入 CairoPainter 且显著压低色彩数；
  // 2) AliasedGlyphSink 将代码区色彩收敛至纯主题调色板（<= 16 色）；
  // 3) resolve_x11_display_profile(X11DisplayCaps) 独立于环境变量正确决策。
  {
    auto count_unique_colors = [&](ui::GlyphRasterMode gm, int& out_non_bg) -> size_t {
      ui::Workspace gws(ui::resolve_theme("Quanta Light"));
      gws.set_glyph_mode_default(gm);
      gws.open_folder(dir.string());
      gws.open_or_focus(file.string());
      cairo_surface_t* surf = cairo_image_surface_create(CAIRO_FORMAT_RGB24, 1280, 860);
      cairo_t* cr = cairo_create(surf);
      ui::CairoPainter cp(cr, 1280, 860, 15, gm);
      gws.set_metrics(cp.advance(), cp.advance_wide(), cp.line_height(), cp.ascent());
      gws.resize(1280, 860);
      gws.draw(cp);
      cairo_surface_flush(surf);
      const unsigned char* px = cairo_image_surface_get_data(surf);
      const int stride = cairo_image_surface_get_stride(surf);
      std::unordered_set<uint32_t> uniq;
      const uint32_t bg =
          *reinterpret_cast<const uint32_t*>(px + 140 * stride + 350 * 4) & 0xFFFFFFu;
      out_non_bg = 0;
      for (int y = 120; y < 780; ++y) {
        const uint32_t* row = reinterpret_cast<const uint32_t*>(px + y * stride);
        for (int x = 320; x < 1050; ++x) {
          const uint32_t c = row[x] & 0xFFFFFFu;
          uniq.insert(c);
          if (c != bg) ++out_non_bg;
        }
      }
      cairo_destroy(cr);
      cairo_surface_destroy(surf);
      return uniq.size();
    };

    int non_bg_aa = 0;
    int non_bg_quant = 0;
    int non_bg_aliased = 0;
    const size_t colors_aa = count_unique_colors(ui::GlyphRasterMode::Default, non_bg_aa);
    const size_t colors_quant =
        count_unique_colors(ui::GlyphRasterMode::SubpixelQuantized, non_bg_quant);
    const size_t colors_aliased = count_unique_colors(ui::GlyphRasterMode::Aliased, non_bg_aliased);
    check(non_bg_quant > 500 && colors_aa > 64 && colors_quant <= 192,
          "SubpixelQuantized 保留亚像素锐度同时把代码区色彩压入 Tight 256 色调色板（<= 192 色）");
    check(non_bg_aliased > 500 && colors_aliased <= 16,
          "Aliased 把代码区颜色从抗锯齿渐变色收敛到纯主题调色板（<= 16 色）");

    // 直接注入自定义参数化的 GlyphSink（4 级 × 4 相位）验证可插拔接口
    {
      cairo_surface_t* surf = cairo_image_surface_create(CAIRO_FORMAT_RGB24, 600, 120);
      cairo_t* cr = cairo_create(surf);
      auto custom_sink = ui::create_quantized_subpixel_glyph_sink(
          ui::QuantizedSubpixelConfig{4, 4, CAIRO_SUBPIXEL_ORDER_RGB, CAIRO_HINT_STYLE_SLIGHT});
      check(custom_sink && std::strcmp(custom_sink->name(), "subpixel_quantized") == 0,
            "create_quantized_subpixel_glyph_sink 返回可插拔参数化实现");
      ui::CairoPainter cp(cr, 600, 120, 15, std::move(custom_sink));
      cp.fill(ui::Rect{0, 0, 600, 120}, ui::Color::hex(0xFFFFFF));
      cp.text(12, 40, "int main() { return 0; }", ui::Color::hex(0x222222));
      cairo_surface_flush(surf);
      const unsigned char* px = cairo_image_surface_get_data(surf);
      const int stride = cairo_image_surface_get_stride(surf);
      std::unordered_set<uint32_t> u;
      for (int y = 0; y < 120; ++y) {
        const uint32_t* row = reinterpret_cast<const uint32_t*>(px + y * stride);
        for (int x = 0; x < 600; ++x) u.insert(row[x] & 0xFFFFFFu);
      }
      check(u.size() > 2 && u.size() <= 64, "注入 4 级参数化 GlyphSink 渲染结果颜色严格收敛");
      cairo_destroy(cr);
      cairo_surface_destroy(surf);
    }

    platform::X11DisplayCaps local_caps{};
    local_caps.dri3 = true;
    const platform::X11DisplayProfile local_prof = platform::resolve_x11_display_profile(local_caps);
    check(local_prof.smooth_scroll && local_prof.wheel_rows == 3 &&
              local_prof.glyph_mode == ui::GlyphRasterMode::Default,
          "X11DisplayCaps 本地显示策略启用平滑滚动、3 行步长与 Default 字形");

    // 统一 FocusArea 路由：切换焦点的同时自动清除其他控件残留输入状态，彻底杜绝串键。
    ws.open_or_focus(file.string());
    ui::KeyEvent open_search_ev;
    open_search_ev.ctrl = true;
    open_search_ev.shift = true;
    open_search_ev.code = 'f';
    ws.key(open_search_ev);
    check(ws.focus_area() == ui::Workspace::FocusArea::SearchView,
          "Ctrl+Shift+F 将统一焦点切换到 SearchView");
    ws.text("leak_check");
    ws.toggle_terminal();
    check(ws.focus_area() == ui::Workspace::FocusArea::Terminal && ws.term_focused(),
          "toggle_terminal 将焦点切换到 Terminal 并自动撤销 SearchView 焦点");
    ws.text("echo ok");
    check(!ws.dirty(), "FocusArea 互斥路由确保搜索与终端输入均不泄漏进编辑器正文");
    ws.toggle_terminal();
    check(ws.focus_area() == ui::Workspace::FocusArea::Editor && !ws.term_focused(),
          "关闭终端后焦点自动回归 Editor");

    platform::X11DisplayCaps vnc_caps{};
    vnc_caps.vnc_extension = true;
    const platform::X11DisplayProfile vnc_prof = platform::resolve_x11_display_profile(vnc_caps);
    check(!vnc_prof.smooth_scroll && vnc_prof.wheel_rows == 6 &&
              vnc_prof.glyph_mode == ui::GlyphRasterMode::SubpixelQuantized,
          "X11DisplayCaps VNC 能力位开启 6 行步长、关闭平滑滚动并选用 SubpixelQuantized");

    const char* prev_vnc = std::getenv("VNCDESKTOP");
    const std::string saved_vnc = prev_vnc ? prev_vnc : "";
#ifdef _WIN32
    _putenv_s("VNCDESKTOP", "1");
#else
    setenv("VNCDESKTOP", "1", 1);
#endif
    if (Display* dpy = XOpenDisplay(nullptr)) {
      const platform::X11DisplayProfile prof = platform::detect_x11_display_profile(dpy);
      check(!prof.smooth_scroll && prof.wheel_rows == 6 &&
                prof.glyph_mode == ui::GlyphRasterMode::SubpixelQuantized,
            "检测到 VNC 时默认启用 6 行步长、关闭平滑滚动并启用 SubpixelQuantized");
      auto backend = platform::create_x11_present_backend(dpy);
      check(backend && std::strcmp(backend->name(), "shm") == 0,
            "本地 VNC 下仍优先保留零拷贝 SHM 后端以避免 CPU 翻倍");
      XCloseDisplay(dpy);
    }
#ifdef _WIN32
    _putenv_s("VNCDESKTOP", saved_vnc.c_str());
#else
    if (prev_vnc)
      setenv("VNCDESKTOP", saved_vnc.c_str(), 1);
    else
      unsetenv("VNCDESKTOP");
#endif
  }
#endif
}

void test_real_ssh_remote(const fs::path& root) {
  (void)root;
  const char* host_env = std::getenv("QUANTA_TEST_REMOTE_SSH");
  const char* pass_env = std::getenv("QUANTA_TEST_REMOTE_SSH_PASSWORD");
  if (!host_env || !*host_env || !pass_env || !*pass_env) {
    std::printf("SKIP 未设置 QUANTA_TEST_REMOTE_SSH / QUANTA_TEST_REMOTE_SSH_PASSWORD，跳过真实 SSH 远端回归\n");
    return;
  }
  auto sess = platform::RemoteSession::create();
  // askpass 助手用生产入口 quanta(.exe)，与真实客户端走的同一路径；测试二进制自身只负责回环 IPC 应答。
  std::string self_exe = platform::current_executable_path();
  if (const char* self_env = std::getenv("QUANTA_TEST_REMOTE_SELF"); self_env && *self_env) {
    self_exe = self_env;
  } else {
    const std::string sibling =
        core::from_path(core::to_path(self_exe).parent_path() / "quanta.exe");
    std::error_code ec;
    if (fs::is_regular_file(core::to_path(sibling), ec)) self_exe = sibling;
  }
  const bool started = sess->start_connect(host_env, self_exe, [] {});
  check(started, "真实 SSH：RemoteSession 启动 ssh 子进程");
  if (!started) {
    std::printf("     启动失败: %s\n", sess->last_error().c_str());
    return;
  }
  int prompts = 0;
  for (int i = 0; i < 3000; ++i) {
    platform::AskpassPrompt req;
    if (sess->askpass().poll_request(req)) {
      ++prompts;
      std::printf("     askpass[%d]: %s\n", prompts, req.prompt.c_str());
      sess->askpass().respond(req.id, true, pass_env);
    }
    const auto state = sess->state();
    if (state == platform::RemoteConnState::Ready ||
        state == platform::RemoteConnState::Failed ||
        state == platform::RemoteConnState::Disconnected)
      break;
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
  }
  if (sess->state() != platform::RemoteConnState::Ready) {
    std::printf("     状态未就绪: state=%d err=%s prompts=%d\n",
                static_cast<int>(sess->state()), sess->last_error().c_str(), prompts);
    check(false, "真实 SSH：完成 quanta-agent 上传与握手进入 Ready");
    sess->disconnect();
    return;
  }
  check(true, "真实 SSH：完成 quanta-agent 上传与握手进入 Ready");
  check(!sess->home_dir().empty() && !sess->remote_arch().empty(),
        "真实 SSH：读取远端 HOME 与架构");
  std::printf("     home=%s arch=%s prompts=%d\n", sess->home_dir().c_str(),
              sess->remote_arch().c_str(), prompts);

  const std::string dir = "/tmp/quanta-win-e2e";
  int rc = -1;
  sess->exec("rm -rf " + dir + " && mkdir -p " + dir, &rc);
  core::Vfs& vfs = sess->vfs();
  const std::string file = dir + "/hello.cpp";
  const bool wrote = vfs.write_file_atomic(file, "int remote_value() { return 21; }\n");
  std::string text;
  const bool read_back = vfs.read_file(file, text);
  check(wrote && read_back && text.find("remote_value") != std::string::npos,
        "真实 SSH：RemoteVfs 写入并回读远端文件");
  const auto hits = sess->search({dir}, "remote_value", 20, {}, {}, {});
  check(hits.hits.size() == 1 && hits.hits[0].line == 1,
        "真实 SSH：远端 agent 就地搜索命中");

  auto proc = sess->create_process_host();
  proc->start("printf 'WIN_REMOTE_PROC_OK'");
  std::string proc_out;
  for (int i = 0; i < 200; ++i) {
    proc_out += proc->take_output();
    if (proc->poll() >= 0) {
      proc_out += proc->take_output();
      break;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
  }
  check(proc_out.find("WIN_REMOTE_PROC_OK") != std::string::npos,
        "真实 SSH：远端 ProcessHost 执行命令并回传输出");

  auto sh = sess->create_shell();
  const bool shell_ok = sh->start(dir, 90, 28) && sh->running();
  sh->write("echo WIN_REMOTE_PTY_OK\n");
  std::string pty_out;
  for (int i = 0; i < 300; ++i) {
    pty_out += sh->read();
    if (pty_out.find("WIN_REMOTE_PTY_OK") != std::string::npos) break;
    std::this_thread::sleep_for(std::chrono::milliseconds(15));
  }
  check(shell_ok && pty_out.find("WIN_REMOTE_PTY_OK") != std::string::npos,
        "真实 SSH：远端交互式 PTY 双向收发");
  sh->stop();
  sess->exec("rm -rf " + dir);
  sess->disconnect();
}

void test_remote_ssh_and_agent_integration(const fs::path& root) {
  // 1) ~/.ssh/config 解析：支持 Host/HostName/User/Port/Include，跳过通配符。
  {
    const fs::path fake_home = root / "ssh_home";
    const fs::path ssh_dir = fake_home / ".ssh";
    fs::create_directories(ssh_dir / "conf.d");
    {
      std::ofstream out(ssh_dir / "conf.d" / "quant.conf");
      out << "Host gpu-node\n"
          << "  HostName 10.20.30.40\n"
          << "  User quant\n"
          << "  Port 2222\n";
    }
    {
      std::ofstream out(ssh_dir / "config");
      out << "Include conf.d/*.conf\n"
          << "# 注释行\n"
          << "Host devbox devbox-alias\n"
          << "  HostName 192.168.1.9\n"
          << "  User alice\n"
          << "Host *\n"
          << "  ServerAliveInterval 15\n";
    }
    const char* prev_home = std::getenv("HOME");
    const std::string saved_home = prev_home ? prev_home : "";
#ifndef _WIN32
    setenv("HOME", fake_home.string().c_str(), 1);
#endif
    const auto hosts = platform::parse_ssh_config_hosts();
#ifndef _WIN32
    if (prev_home)
      setenv("HOME", saved_home.c_str(), 1);
    else
      unsetenv("HOME");
#endif
#ifndef _WIN32
    check(hosts.size() == 3 && hosts[0].alias == "gpu-node" &&
              hosts[0].hostname == "10.20.30.40" && hosts[0].user == "quant" &&
              hosts[0].port == "2222" && hosts[1].alias == "devbox" &&
              hosts[2].alias == "devbox-alias",
          "parse_ssh_config_hosts 正确解析 Include、多别名与连接参数并跳过 Host *");
#else
    (void)hosts;
#endif
  }

  // 2) SshAskpassServer 回环 IPC：异步弹窗提示与明文返回（口令不走磁盘）。
  {
    platform::SshAskpassServer srv;
    std::atomic<bool> woken{false};
    check(srv.start(platform::current_executable_path(), [&] { woken.store(true); }),
          "SshAskpassServer 启动回环 TCP 监听");
#ifndef _WIN32
    const std::string ipc = srv.ipc_env();
    std::string resp_secret;
    std::thread helper([&] {
      const char* prev_ipc = std::getenv("QUANTA_ASKPASS_IPC");
      const std::string saved_ipc = prev_ipc ? prev_ipc : "";
      setenv("QUANTA_ASKPASS_IPC", ipc.c_str(), 1);
      int p[2]{-1, -1};
      if (::pipe(p) == 0) {
        const pid_t pid = ::fork();
        if (pid == 0) {
          ::dup2(p[1], STDOUT_FILENO);
          ::close(p[0]);
          ::close(p[1]);
          const std::optional<int> rc = platform::maybe_run_ssh_askpass_helper(
              std::vector<std::string>{"quanta", "Enter passphrase for key '/id_ed25519':"});
          _exit(rc.value_or(2));
        }
        ::close(p[1]);
        char buf[256];
        ssize_t n = 0;
        while ((n = ::read(p[0], buf, sizeof(buf))) > 0)
          resp_secret.append(buf, static_cast<size_t>(n));
        ::close(p[0]);
        int st = 0;
        ::waitpid(pid, &st, 0);
      }
      if (prev_ipc)
        setenv("QUANTA_ASKPASS_IPC", saved_ipc.c_str(), 1);
      else
        unsetenv("QUANTA_ASKPASS_IPC");
    });

    platform::AskpassPrompt req;
    bool got_req = false;
    for (int i = 0; i < 100; ++i) {
      if (srv.poll_request(req)) {
        got_req = true;
        break;
      }
      std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    check(got_req && req.masked &&
              req.prompt.find("Enter passphrase") != std::string::npos,
          "SshAskpassServer 收到掩码口令请求并唤醒 UI");
    srv.respond(req.id, true, "passphrase-42");
    helper.join();
    check(resp_secret == "passphrase-42\n",
          "SSH_ASKPASS 子进程完整收到主进程提交的口令并写出 stdout");
#endif
  }

#if defined(__linux__)
  // 3) 真实 quanta-agent 管道联调：RemoteVfs + Search + PTY + ProcessHost + Workspace 就地切换
  const fs::path exe_dir = fs::path(platform::current_executable_path()).parent_path();
  const fs::path agent_bin = exe_dir / "quanta-agent";
  if (fs::exists(agent_bin)) {
    const fs::path remote_proj = root / "remote_proj";
    fs::create_directories(remote_proj / "src");
    {
      std::ofstream out(remote_proj / "src" / "main.cpp");
      out << "int factor_alpha() { return 7; }\n";
    }

    auto sess = platform::RemoteSession::create();
    check(sess->start_command({agent_bin.string()}, "mock-ssh-linux"),
          "RemoteSession 启动真实 quanta-agent 子进程");
    for (int i = 0; i < 100 && sess->state() == platform::RemoteConnState::Connecting; ++i) {
      std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    check(sess->state() == platform::RemoteConnState::Ready && !sess->home_dir().empty(),
          "RemoteSession 完成 RemoteMux hello 握手进入 Ready 状态");
    check(sess->progress() == "已连接", "RemoteSession::progress 在握手完成后显示已连接");

    core::Vfs& rvfs = sess->vfs();
    check(rvfs.is_remote(), "RemoteVfs 标记为远端");
    const std::string rfile = (remote_proj / "src" / "main.cpp").string();
    std::string rtext;
    check(rvfs.read_file(rfile, rtext) && rtext.find("factor_alpha") != std::string::npos,
          "RemoteVfs 读取远端文件内容");
    check(rvfs.write_file_atomic(rfile, "int factor_alpha() { return 42; }\n") &&
              rvfs.read_file(rfile, rtext) && rtext.find("42") != std::string::npos,
          "RemoteVfs 原子写入并回读新内容");

    const auto hits = sess->search({remote_proj.string()}, "factor_alpha", 50, {}, {}, {});
    check(hits.hits.size() == 1 && hits.hits[0].line == 1,
          "RemoteSession::search 在远端 agent 就地检索返回精确命中");

    auto pr = sess->create_process_host();
    pr->start("printf 'REMOTE_PROC_OK'");
    std::string proc_out;
    for (int i = 0; i < 100; ++i) {
      proc_out += pr->take_output();
      if (pr->poll() >= 0) {
        proc_out += pr->take_output();
        break;
      }
      std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    check(proc_out.find("REMOTE_PROC_OK") != std::string::npos,
          "RemoteProcessHost 通过 RemoteMux 执行远端命令并回传输出");

    auto sh = sess->create_shell();
    check(sh->start(remote_proj.string(), 90, 28) && sh->running(),
          "RemoteShell 在远端打开交互式 PTY");
    sh->write("echo REMOTE_PTY_OK\n");
    std::string pty_out;
    for (int i = 0; i < 150; ++i) {
      pty_out += sh->read();
      if (pty_out.find("REMOTE_PTY_OK") != std::string::npos) break;
      std::this_thread::sleep_for(std::chrono::milliseconds(15));
    }
    check(pty_out.find("REMOTE_PTY_OK") != std::string::npos,
          "RemoteShell 双向收发 PTY 数据正常");
    sh->stop();

    // Workspace + HostServices 就地切换到 RemoteVfs 与切回本地
    ui::Workspace ws(ui::resolve_theme("Quanta Dark"));
    platform::HostServices svc;
    platform::bind_workspace_host(ws, svc, "headless", "gdb", false);
    ws.resize(1280, 800);
    ws.set_metrics(9, 18, 20, 15);
    ws.open_folder(root.string());
    ws.open_or_focus((remote_proj / "src" / "main.cpp").string());

    ws.set_vfs(&rvfs);
    ws.reset_for_remote_switch(remote_proj.string());
    ws.set_remote_status("quant@gpu-node", true, false);
    check(ws.is_remote() && ws.root_dir() == remote_proj.string(),
          "Workspace 就地切换到 RemoteVfs 根目录");
    ws.open_or_focus(rfile);
    check(ws.tab_count() == 1, "Workspace 通过 RemoteVfs 打开远端文件");

    bool clicked_remote = false;
    ws.on_remote_action = [&] { clicked_remote = true; };
    cairo_surface_t* surf = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, 1280, 800);
    cairo_t* cr = cairo_create(surf);
    ui::CairoPainter painter(cr, 1280, 800, 15);
    ws.draw(painter);
    cairo_destroy(cr);
    cairo_surface_destroy(surf);
    ws.mouse_down(12, 790, 1);
    check(clicked_remote, "点击左下角状态栏 SSH 徽标触发 on_remote_action");

    ws.set_vfs(&core::local_vfs());
    ws.reset_for_remote_switch(root.string());
    ws.set_remote_status("", false, false);
    check(!ws.is_remote() && ws.root_dir() == root.string(),
          "Workspace 就地切回 LocalVfs 根目录");
    sess->disconnect();
  }

  // 4) 真实 OpenSSH + sshd + passphrase 秘钥 + SSH_ASKPASS + 首次自动上传 quanta-agent 端到端回归
  if (fs::exists("/usr/sbin/sshd") && fs::exists(agent_bin)) {
    const fs::path sshd_dir = root / "real_sshd";
    const fs::path ssh_cli = root / "real_cli";
    const fs::path fake_xdg_cache = root / "remote_xdg_cache";
    fs::create_directories(sshd_dir);
    fs::create_directories(ssh_cli);
    fs::create_directories(fake_xdg_cache);

    const std::string cmd_gen_host =
        "ssh-keygen -q -t ed25519 -N '' -f " + core::shell::posix_quote((sshd_dir / "host").string());
    const std::string cmd_gen_user =
        "ssh-keygen -q -t ed25519 -N 'quanta-ssh-secret' -f " +
        core::shell::posix_quote((ssh_cli / "id_test").string());
    if (std::system(cmd_gen_host.c_str()) == 0 && std::system(cmd_gen_user.c_str()) == 0) {
      fs::copy_file(ssh_cli / "id_test.pub", sshd_dir / "auth_keys",
                    fs::copy_options::overwrite_existing);
      ::chmod(sshd_dir.c_str(), 0700);
      ::chmod(ssh_cli.c_str(), 0700);
      ::chmod((sshd_dir / "host").c_str(), 0600);
      ::chmod((sshd_dir / "auth_keys").c_str(), 0600);
      ::chmod((ssh_cli / "id_test").c_str(), 0600);

      // 挑一个临时空闲端口给 sshd -D
      int port = 0;
      {
        int sock = ::socket(AF_INET, SOCK_STREAM, 0);
        if (sock >= 0) {
          sockaddr_in addr{};
          addr.sin_family = AF_INET;
          addr.sin_port = 0;
          addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
          if (::bind(sock, reinterpret_cast<const sockaddr*>(&addr), sizeof(addr)) == 0) {
            socklen_t len = sizeof(addr);
            if (::getsockname(sock, reinterpret_cast<sockaddr*>(&addr), &len) == 0)
              port = ntohs(addr.sin_port);
          }
          ::close(sock);
        }
      }

      if (port > 0) {
        {
          std::ofstream cfg(sshd_dir / "sshd_config");
          cfg << "Port " << port << "\n"
              << "ListenAddress 127.0.0.1\n"
              << "HostKey " << (sshd_dir / "host").string() << "\n"
              << "AuthorizedKeysFile " << (sshd_dir / "auth_keys").string() << "\n"
              << "PasswordAuthentication no\n"
              << "KbdInteractiveAuthentication no\n"
              << "PubkeyAuthentication yes\n"
              << "StrictModes no\n"
              << "UsePAM no\n"
              << "SetEnv XDG_CACHE_HOME=" << fake_xdg_cache.string() << "\n"
              << "AcceptEnv XDG_CACHE_HOME\n";
        }
        const std::string cfg_path = (sshd_dir / "sshd_config").string();
        const std::string log_path = (sshd_dir / "sshd.log").string();
        const pid_t sshd_pid = ::fork();
        if (sshd_pid == 0) {
          int devnull = ::open("/dev/null", O_RDWR);
          if (devnull >= 0) {
            ::dup2(devnull, STDIN_FILENO);
            ::dup2(devnull, STDOUT_FILENO);
            ::dup2(devnull, STDERR_FILENO);
            if (devnull > 2) ::close(devnull);
          }
          ::execl("/usr/sbin/sshd", "/usr/sbin/sshd", "-D", "-E", log_path.c_str(), "-f",
                  cfg_path.c_str(), static_cast<char*>(nullptr));
          ::_exit(127);
        }
        if (sshd_pid > 0) {
          bool listening = false;
          for (int wt = 0; wt < 50; ++wt) {
            int w_st = 0;
            if (::waitpid(sshd_pid, &w_st, WNOHANG) != 0) break;
            int probe = ::socket(AF_INET, SOCK_STREAM, 0);
            if (probe >= 0) {
              sockaddr_in addr{};
              addr.sin_family = AF_INET;
              addr.sin_port = htons(static_cast<uint16_t>(port));
              addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
              if (::connect(probe, reinterpret_cast<const sockaddr*>(&addr), sizeof(addr)) == 0) {
                ::close(probe);
                listening = true;
                break;
              }
              ::close(probe);
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(30));
          }
          (void)listening;
          const char* cur_user = std::getenv("USER");
          const std::string user_name = cur_user && *cur_user ? cur_user : "root";
          const fs::path cli_cfg = ssh_cli / "config";
          {
            std::ofstream cc(cli_cfg);
            cc << "Host real-quanta-ssh\n"
               << "  HostName 127.0.0.1\n"
               << "  Port " << port << "\n"
               << "  User " << user_name << "\n"
               << "  IdentityFile " << (ssh_cli / "id_test").string() << "\n"
               << "  IdentitiesOnly yes\n"
               << "  UserKnownHostsFile " << (ssh_cli / "known_hosts").string() << "\n"
               << "  StrictHostKeyChecking accept-new\n"
               << "  SendEnv XDG_CACHE_HOME\n";
          }
          ::chmod(cli_cfg.c_str(), 0600);

          const char* prev_cfg = std::getenv("QUANTA_SSH_CONFIG");
          const std::string saved_cfg = prev_cfg ? prev_cfg : "";
          const char* prev_sock = std::getenv("SSH_AUTH_SOCK");
          const std::string saved_sock = prev_sock ? prev_sock : "";
          const char* prev_xc = std::getenv("XDG_CACHE_HOME");
          const std::string saved_xc = prev_xc ? prev_xc : "";
          setenv("QUANTA_SSH_CONFIG", cli_cfg.string().c_str(), 1);
          setenv("SSH_AUTH_SOCK", "", 1);  // 强制走私钥 passphrase 弹窗，不借宿主的 ssh-agent
          setenv("XDG_CACHE_HOME", fake_xdg_cache.string().c_str(), 1);

          ui::Workspace ws(ui::resolve_theme("Quanta Dark"));
          platform::HostServices svc;
          svc.self_exe_path = platform::current_executable_path();
          platform::bind_workspace_host(ws, svc, "headless", "gdb", false);
          ws.resize(1280, 800);
          ws.set_metrics(9, 18, 20, 15);
          platform::start_remote_connect(ws, svc, "real-quanta-ssh", sshd_dir.string());

          bool saw_passphrase_prompt = false;
          bool became_ready = false;
          for (int i = 0; i < 400; ++i) {
            platform::pump_workspace_runtime(ws, svc);
            if (svc.askpass_active) {
              saw_passphrase_prompt = true;
              // 模拟用户在 Prompt::open_auth 里输入 passphrase 并回车提交
              ws.text("quanta-ssh-secret");
              ui::KeyEvent enter;
              enter.key = ui::Key::Enter;
              ws.key(enter);
            }
            if (ws.is_remote() && svc.active_remote &&
                svc.active_remote->state() == platform::RemoteConnState::Ready) {
              became_ready = true;
              break;
            }
            if (!svc.pending_remote && !svc.active_remote) break;
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
          }
          check(saw_passphrase_prompt,
                "真实 OpenSSH 连接带密码私钥触发了 Workspace 异步 askpass 弹窗");
          check(became_ready,
                "真实 OpenSSH 首次自动上传 quanta-agent 并完成原地切换进入 Ready");
          if (became_ready) {
            std::string ssh_file_text;
            check(ws.vfs_ref().read_file((sshd_dir / "sshd_config").string(), ssh_file_text) &&
                      ssh_file_text.find("ListenAddress 127.0.0.1") != std::string::npos,
                  "真实 OpenSSH 通道经 RemoteVfs 读取远端文件内容成功");

            // 验证活动栏打开专用“远程开发 (SSH)”侧边栏并渲染完整卡片/主机/目录行
            ws.open_remote_sidebar();
            check(ws.remote_panel().visible(), "Remote 专用侧边栏可通过活动栏或命令展开");
            {
              cairo_surface_t* s2 = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, 1280, 800);
              cairo_t* cr2 = cairo_create(s2);
              ui::CairoPainter p2(cr2, 1280, 800, 15);
              ws.draw(p2);
              cairo_destroy(cr2);
              cairo_surface_destroy(s2);
            }

            platform::switch_to_local(ws, svc);
            check(!ws.is_remote(), "真实 OpenSSH 会话断开并切回本地工作区");
          }

          // 再测不带目录连接：进入 Ready 后自动弹出“选择远端项目目录”而不是呆在家目录
          {
            ui::Workspace ws2(ui::resolve_theme("Quanta Dark"));
            platform::HostServices svc2;
            svc2.self_exe_path = platform::current_executable_path();
            platform::bind_workspace_host(ws2, svc2, "headless", "gdb", false);
            ws2.resize(1280, 800);
            ws2.set_metrics(9, 18, 20, 15);
            platform::start_remote_connect(ws2, svc2, "real-quanta-ssh", "",
                                           platform::RemoteOpenMode::SmartPicker);
            bool ready2 = false;
            for (int i = 0; i < 400; ++i) {
              platform::pump_workspace_runtime(ws2, svc2);
              if (svc2.askpass_active) {
                ws2.text("quanta-ssh-secret");
                ui::KeyEvent enter;
                enter.key = ui::Key::Enter;
                ws2.key(enter);
              }
              if (ws2.is_remote() && svc2.active_remote &&
                  svc2.active_remote->state() == platform::RemoteConnState::Ready) {
                ready2 = true;
                break;
              }
              if (!svc2.pending_remote && !svc2.active_remote) break;
              std::this_thread::sleep_for(std::chrono::milliseconds(20));
            }
            PositionPainter pp2;
            ws2.draw(pp2);
            const bool saw_repo_picker = std::any_of(
                pp2.entries.begin(), pp2.entries.end(),
                [](const auto& e) { return e.text.find("浏览远端目录") != std::string::npos; });
            check(ready2 && saw_repo_picker && ws2.root_dir().empty(),
                  "未指定目录连入远端时先弹选框且不提前打开远端家目录");
            if (ready2) platform::switch_to_local(ws2, svc2);
          }

          // 回归验证：远端工程 .quanta/settings.json 里的主题/字号/侧栏宽度不覆盖本机显示设置
          {
            const fs::path remote_proj = sshd_dir / "proj-4k";
            write_file(remote_proj / ".quanta" / "settings.json",
                       R"({"theme":"Solarized Light","font_size":23,"sidebar_width":480,"indent":2,"recent":["/home/wtz/autofs_probe/missing.cpp"]})");
            write_file(remote_proj / "src" / "main.cpp", "int main() {}\n");
            ui::Workspace ws5(ui::resolve_theme("Quanta Dark"));
            platform::HostServices svc5;
            svc5.self_exe_path = platform::current_executable_path();
            platform::bind_workspace_host(ws5, svc5, "headless", "gdb", false);
            ws5.resize(1280, 800);
            ws5.set_metrics(9, 18, 20, 15);
            platform::start_remote_connect(ws5, svc5, "real-quanta-ssh", remote_proj.string(),
                                           platform::RemoteOpenMode::DirectFolder);
            bool ready5 = false;
            for (int i = 0; i < 400; ++i) {
              platform::pump_workspace_runtime(ws5, svc5);
              if (svc5.askpass_active) {
                ws5.text("quanta-ssh-secret");
                ui::KeyEvent enter;
                enter.key = ui::Key::Enter;
                ws5.key(enter);
              }
              if (ws5.is_remote() && svc5.active_remote &&
                  svc5.active_remote->state() == platform::RemoteConnState::Ready) {
                ready5 = true;
                break;
              }
              if (!svc5.pending_remote && !svc5.active_remote) break;
              std::this_thread::sleep_for(std::chrono::milliseconds(20));
            }
            check(ready5 && ws5.font_px() == 15 && ws5.theme_name() == "Quanta Dark" &&
                      ws5.settings().indent() == 2,
                  "远端工程配置只继承缩进等编辑规则而不覆盖本机主题与字号");
            PositionPainter wp;
            ws5.draw(wp);
            check(std::any_of(wp.texts.begin(), wp.texts.end(),
                              [](const std::string& t) { return t == "missing.cpp"; }),
                  "远端欢迎页正常展示远端最近文件且不触发本地 stat");
            ws5.open_path((remote_proj / "src" / "main.cpp").string());
            PositionPainter bp;
            ws5.draw(bp);
            double bx = 0, by = 0;
            for (const auto& e : bp.entries) {
              if (e.text == "src" && e.baseline > 60 && e.baseline < 92) {
                bx = e.x + 4;
                by = e.baseline - 4;
                break;
              }
            }
            check(bx > 0, "远端工程打开文件后在面包屑栏渲染 src 目录段");
            if (bx > 0) {
              ws5.mouse_down(bx, by, false);
              PositionPainter pp;
              ws5.draw(pp);
              check(std::any_of(pp.texts.begin(), pp.texts.end(),
                                [](const std::string& t) { return t == "main.cpp"; }),
                    "远端面包屑目录点击经由 core::Vfs 正常弹出目录文件");
            }
            if (ready5) platform::switch_to_local(ws5, svc5);
          }

          // 也验证粘贴完整 `ssh -p <port> real-quanta-ssh` 字符串能正常解析并直连
          {
            ui::Workspace ws3(ui::resolve_theme("Quanta Light"));
            platform::HostServices svc3;
            svc3.self_exe_path = platform::current_executable_path();
            platform::bind_workspace_host(ws3, svc3, "headless", "gdb", false);
            ws3.resize(1280, 800);
            ws3.set_metrics(9, 18, 20, 15);
            platform::start_remote_connect(
                ws3, svc3, "  ssh -p " + std::to_string(port) + " real-quanta-ssh  ",
                sshd_dir.string());
            bool ready3 = false;
            for (int i = 0; i < 400; ++i) {
              platform::pump_workspace_runtime(ws3, svc3);
              if (svc3.askpass_active) {
                ws3.text("quanta-ssh-secret");
                ui::KeyEvent enter;
                enter.key = ui::Key::Enter;
                ws3.key(enter);
              }
              if (ws3.is_remote() && svc3.active_remote &&
                  svc3.active_remote->state() == platform::RemoteConnState::Ready) {
                ready3 = true;
                break;
              }
              if (!svc3.pending_remote && !svc3.active_remote) break;
              std::this_thread::sleep_for(std::chrono::milliseconds(20));
            }
            check(ready3, "start_remote_connect 容错解析粘贴的 ssh -p user@host 命令并成功连接");
            if (ready3) platform::switch_to_local(ws3, svc3);
          }

          // 回归验证：直接点击 RemotePanel 内的“连接”按钮（悬停后右端 + 按钮）不会产生悬垂引用
          {
            ui::Workspace ws4(ui::resolve_theme("Quanta Light"));
            platform::HostServices svc4;
            svc4.self_exe_path = platform::current_executable_path();
            platform::bind_workspace_host(ws4, svc4, "headless", "gdb", false);
            ws4.resize(1280, 800);
            ws4.set_metrics(9, 18, 20, 15);
            cairo_surface_t* surf = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, 1280, 800);
            cairo_t* cr = cairo_create(surf);
            ui::CairoPainter painter(cr, 1280, 800, 15);
            ws4.draw(painter);
            // 点击活动栏远程开发图标打开面板并同步 ssh config 列表
            ws4.mouse_down(24, 30 + 8 + 5 * 46 + 20, false);
            ws4.draw(painter);
            // 悬停第一台主机行（“SSH 主机”标题行下面第 1 行）以显示并点击右端 + 连接按钮
            const double host_y = 30 + 34 + 8 + 27 + 13;
            ws4.mouse_move(120, host_y);
            ws4.draw(painter);
            ws4.mouse_down(260, host_y, false);
            cairo_destroy(cr);
            cairo_surface_destroy(surf);
            check(svc4.pending_remote && svc4.pending_remote->target_host() == "real-quanta-ssh",
                  "点击 RemotePanel 连接按钮不因 hosts_ 重建而损坏主机名");
            if (svc4.pending_remote) {
              svc4.pending_remote->disconnect();
              svc4.pending_remote.reset();
            }
          }

          if (prev_cfg) setenv("QUANTA_SSH_CONFIG", saved_cfg.c_str(), 1);
          else unsetenv("QUANTA_SSH_CONFIG");
          if (prev_sock) setenv("SSH_AUTH_SOCK", saved_sock.c_str(), 1);
          else unsetenv("SSH_AUTH_SOCK");
          if (prev_xc) setenv("XDG_CACHE_HOME", saved_xc.c_str(), 1);
          else unsetenv("XDG_CACHE_HOME");

          ::kill(sshd_pid, SIGTERM);
          int st = 0;
          ::waitpid(sshd_pid, &st, 0);
        }
      }
    }
  }
#endif
}

}  // namespace

int main(int argc, char** argv) {
  if (const auto ask_rc = platform::maybe_run_ssh_askpass_helper(argc, argv)) return *ask_rc;
  std::setvbuf(stdout, nullptr, _IONBF, 0);  // 卡死时也能从日志看出跑到了哪个用例
  ui::set_font_provider(platform::make_platform_font_provider());
  // CI 卡死时不要干等 20 分钟：强制退出，日志里能保留最后完成的用例。
  std::thread([] {
    std::this_thread::sleep_for(std::chrono::minutes(8));
    std::fprintf(stderr, "WORKSPACE TEST WATCHDOG: 8 分钟未结束，强制退出\n");
    std::fflush(stderr);
    std::_Exit(3);
  }).detach();
  core::Document::set_replacer(platform::replace_file);
  core::Document::set_syncer(platform::sync_file);
  core::set_dir_lister(platform::list_dir);
  // 截图输出目录：不同机器构建目录可能叫 build 或 build/agent，测试自己保证存在。
  {
    std::error_code ec;
    std::filesystem::create_directories("build/agent", ec);
  }
  TempDir temp;
  const std::string config = (temp.path / "config").string();
  const std::string cache = (temp.path / "cache").string();
  set_env("XDG_CONFIG_HOME", config.c_str());
  set_env("APPDATA", config.c_str());
  set_env("XDG_CACHE_HOME", cache.c_str());
  set_env("LOCALAPPDATA", cache.c_str());
  int shard_idx = 1;
  int shard_total = 1;
  for (int i = 1; i + 1 < argc; ++i) {
    if (std::string_view(argv[i]) == "--shard") {
      std::sscanf(argv[i + 1], "%d/%d", &shard_idx, &shard_total);
      if (shard_total < 1) shard_total = 1;
      shard_idx = std::clamp(shard_idx, 1, shard_total);
    }
  }
  auto run_group = [&](int group_idx) {
    return shard_total == 1 || (group_idx % shard_total) == (shard_idx - 1);
  };
  if (run_group(0)) {
  test_named_recovery(temp.path);
  test_breakpoint_persistence(temp.path);
  test_deleted_source_recovery(temp.path);
  test_untitled_recovery(temp.path);
  test_view_recovery(temp.path);
  test_goto_line_and_column(temp.path);
  test_selection_recovery(temp.path);
  test_split_recovery(temp.path);
  test_scroll_recovery(temp.path);
  test_global_empty_replace(temp.path);
  test_search_excludes_settings(temp.path);
  test_sidebar_search_replace(temp.path);
  test_sidebar_replace_filter_and_step(temp.path);
  test_sidebar_replace_pending_query(temp.path);
  test_sidebar_replace_while_searching(temp.path);
  test_global_replace_preserve_case(temp.path);
  test_find_bar_click_editor_and_replace_toggle(temp.path);
  test_global_replace_cancellation(temp.path);
  test_global_replace_partial_failure(temp.path);
  test_local_regex_replace(temp.path);
  test_cpp_compile_uses_workspace_temp(temp.path);
  test_compile_problems_ansi(temp.path);
  test_workspace_f5_continue_inline(temp.path);
  test_workspace_f5_gdb(temp.path);
  test_workspace_chinese_path_debug(temp.path);
  test_workspace_long_path_debug(temp.path);
  test_debug_adapter_crash_recovery(temp.path);
  test_launch_json_comments(temp.path);
  test_launch_just_my_code_scripted(temp.path);
  test_launch_explicit_program(temp.path);
  test_launch_env_file(temp.path);
  test_launch_language_selection(temp.path);
  test_debug_configuration_picker(temp.path);
  test_launch_unicode_workspace_path(temp.path);
  test_launch_config_generation(temp.path);
  test_launch_config_target_selection(temp.path);
  test_cmake_status_bar_sync(temp.path);
  test_cmake_status_bar_auto_config(temp.path);
  test_cmake_status_bar_projects(temp.path);
  test_cmake_status_bar_debug_target(temp.path);
  test_tree_cmake_context_menu(temp.path);
  test_debug_respects_launch_config_language(temp.path);
  test_prelaunch_task(temp.path);
  test_task_dependencies(temp.path);
  test_task_parallel_execution(temp.path);
  test_task_inputs_and_env_file(temp.path);
  test_invalid_launch_json(temp.path);
  test_task_working_directory(temp.path);
  test_process_lifecycle(temp.path);
  }
  if (run_group(1)) {
  test_program_streaming_output(temp.path);
  test_python_run_and_repl(temp.path);
  test_python_debugpy_integration(temp.path);
  test_python_debugpy_exception_breakpoint(temp.path);
  test_python_lsp_uses_project_environment(temp.path);
  test_call_hierarchy_flow(temp.path);
  test_type_hierarchy_flow(temp.path);
  test_workspace_conditional_logpoint(temp.path);
  test_workspace_step_in_out(temp.path);
  test_workspace_watch_and_frames(temp.path);
  test_workspace_exception_filters_scripted(temp.path);
  test_workspace_frame_switch_scripted(temp.path);
  test_lsp_request_timeout(temp.path);
  test_lsp_completion_request_identity(temp.path);
  test_lsp_navigation_request_identity(temp.path);
  test_lsp_disconnect_discards_pending(temp.path);
  test_lsp_restart_resync();
  test_lsp_start_failure_backoff(temp.path);
  test_lsp_manual_restart(temp.path);
  test_lsp_python_start_preflight(temp.path);
  test_lsp_clangd_preflight_and_quick_exit(temp.path);
  test_dap_start_preflight_diagnostics(temp.path);
  test_debug_adapter_exit_command_notice(temp.path);
  test_real_clangd_symbols_and_call_hierarchy(temp.path, "real-clangd");
  test_real_clangd_symbols_and_call_hierarchy(temp.path, std::string(240, 'L'));
  test_real_pylsp_symbols(temp.path);
  test_real_pylsp_workspace_completion(temp.path);
  test_python_jedi_workspace_completion(temp.path);
  test_real_missing_tool_diagnostics(temp.path);
  test_real_clangd_quickfix(temp.path);
  test_workspace_outline_uses_lsp(temp.path);
  test_workspace_file_symbols_uses_lsp(temp.path);
  test_python_attach_dap(temp.path);
  test_launch_json_python_attach(temp.path);
  test_save_normalization(temp.path);
  test_format_on_save(temp.path);
  test_json_format_and_launch_auto_format(temp.path);
  test_real_clang_format(temp.path);
  test_formatter_failure_guidance(temp.path);
  test_format_shorter_document_cursor(temp.path);
  test_workspace_edit_syncs_cursor(temp.path);
  test_document_changes_and_apply_edit(temp.path);
  test_apply_edit_failure_and_partial(temp.path);
  test_malformed_workspace_edit(temp.path);
  test_apply_workspace_edit_unopened_files(temp.path);
  test_apply_workspace_edit_unopened_encoding(temp.path);
  test_apply_workspace_edit_unopened_failures(temp.path);
  test_apply_workspace_edit_opened_path_equivalence(temp.path);
  test_long_line_cairo_render(temp.path);
  test_hundredk_scroll_performance(temp.path);
  test_terminal_output_performance();
  test_disk_reload_safety(temp.path);
  test_tree_multi_delete_via_context_menu(temp.path);
  test_scm_workspace_generation(temp.path);
  test_scm_multi_root_refresh(temp.path);
  test_git_diff_does_not_block_open(temp.path);
  }
  if (run_group(2)) {
  test_git_diff_latest_request_wins(temp.path);
  test_git_diff_same_file_generation(temp.path);
  test_save_then_close_untitled(temp.path);
  test_quit_never_discards_failed_saves(temp.path);
  test_unicode_workspace(temp.path, config);
  test_tree_external_sync(temp.path);
  test_tree_file_operations(temp.path);
  test_tree_copy_paste(temp.path);
  test_tree_drag_move(temp.path);
  test_tree_directory_recursion_guard(temp.path);
  test_dropped_folder_rules(temp.path);
  test_welcome_button_clicks(temp.path);
  test_activity_and_bottom_button_clicks(temp.path);
  test_debug_keeps_program_output_visible(temp.path);
  test_output_selection_copy(temp.path);
  test_breakpoint_context_delete(temp.path);
  test_ipython_completion_popup(temp.path);
  test_output_debug_tabs_and_console(temp.path);
  test_status_bar_menus(temp.path);
  test_status_bar_python_and_bold_cmake(temp.path);
  test_csv_editor_buttons_and_actions(temp.path);
  test_top_menu_commands(temp.path);
  test_debug_inline_hover_and_variables_tree(temp.path);
  test_run_project_picker(temp.path);
  test_top_menu_hover_switch(temp.path);
  test_debug_stop_menu(temp.path);
  test_run_cpp_debug_toolbar_and_folds(temp.path);
  test_debug_evaluation_reset(temp.path);
  test_terminal_tab_clicks();
  test_panel_wheel_scroll(temp.path);
  test_modal_scroll_isolation(temp.path);
  test_modal_drag_isolation(temp.path);
  test_sidebar_scrollbar_vs_resize(temp.path);
  test_markdown_preview_toggle_icon(temp.path);
  test_cmake_completion(temp.path);
  test_tab_context_reveal(temp.path);
  test_modal_right_click_isolation(temp.path);
  test_settings_single_click(temp.path);
  test_settings_apply_and_persist(temp.path);
  test_tab_button_clicks(temp.path);
  test_tab_drag_and_overflow(temp.path);
  }
  if (run_group(3)) {
  test_custom_keymap();
  test_command_arguments(temp.path);
  test_similar_workspace_roots(temp.path);
  test_reopen_same_file(temp.path);
  test_native_path_pickers(temp.path);
  test_timeline_commit_diff_click(temp.path);
  test_diff_tab_split_scroll_and_lifecycle(temp.path);
  test_project_build_command(temp.path);
  test_find_replace_after_undo(temp.path);
  test_find_debounce_large_file(temp.path);
  test_cursor_history_cjk_column(temp.path);
  test_long_path_tree_listing(temp.path);
  test_workspace_long_path_lsp(temp.path);
  test_quit_discard_clears_recovery(temp.path);
  test_ctrl_k_chord_does_not_leak(temp.path);
  test_sidebar_search_escape_returns_to_editor(temp.path);
  test_repl_focus_scoped_to_input(temp.path);
  test_header_source_switch(temp.path);
  test_control_rendering(temp.path);
  test_debug_panel_rendering();
  test_font_face_lifecycle_stress();
  test_cairo_ui_font_split();
  test_terminal_workspace_integration(temp.path);
  test_sidebar_hover_isolation_and_bottom_status_bar(temp.path);
  test_workspace_precise_trackpad_scroll(temp.path);
  test_terminal_trackpad_horizontal_drift_ignored();
  test_terminal_macos_cmd_and_arrow_keys();
  test_image_tab_preview_layout(temp.path);
  test_image_browser(temp.path);
  test_tree_compare_selected_files(temp.path);
  test_editor_scroll_copy_pixel_equivalence();
  test_retained_editor_scroll(temp.path);
  test_markdown_link_open_and_image_status_click(temp.path);
  test_ipython_dock_layout_and_focus(temp.path);
  test_ipython_dock_commands(temp.path);
  test_ipython_dock_launch_and_runtime(temp.path);
  test_terminal_generic_restart_paths(temp.path);
  test_ipython_dock_real_ipython_pty(temp.path);
  test_ipython_data_panel_scrolling();
  test_ipython_data_panel_ui(temp.path);
  test_ipython_spyder_panels(temp.path);
  test_ipython_bridge_launch_injection(temp.path);
  test_ipython_plot_mode_setting(temp.path);
  test_ipython_bridge_real_e2e(temp.path);
  test_git_show_version_rules();
  test_git_command_prefix();
  test_rebased_git_workflow(temp.path);
  test_log_reload_retained_no_ghost(temp.path);
  test_smooth_scroll_reload_no_ghost(temp.path);
  test_two_slot_swapchain_reload_no_ghost(temp.path);
  test_x11_scroll_and_retained_invariants(temp.path);
  test_remote_ssh_and_agent_integration(temp.path);
  test_real_ssh_remote(temp.path);
  // Cmd/Ctrl + Hover 下划线手型光标、点击声明自动弹出 RefPopup 并双击跳转、Gutter Git Diff Peek
  {
    const fs::path proj = temp.path / "nav-diff-peek";
    fs::create_directories(proj);
    const fs::path file = proj / "demo.cpp";
    const std::string src_text =
        "void helper_fn() {\n"
        "  int x = 1;\n"
        "}\n"
        "void caller() {\n"
        "  helper_fn();\n"
        "}\n";
    {
      std::ofstream out(file);
      out << src_text;
    }
    ui::Workspace ws(ui::resolve_theme("Quanta Light"));
    int last_cur = 0;
    ws.on_cursor = [&](int c) { last_cur = c; };
    core::LspClient cpp_lsp;
    auto transport = std::make_unique<ScriptedTransport>();
    ScriptedTransport* tr = transport.get();
    cpp_lsp.attach(std::move(transport));
    ws.set_lsp_servers(&cpp_lsp, nullptr);
    ws.resize(1200, 800);
    ws.set_metrics(9, 18, 20, 15);
    ws.open_folder(proj.string());
    ws.open_path(file.string());
    ws.lsp_tick();
    auto push_msg = [&](const std::string& body) {
      tr->incoming += "Content-Length: " + std::to_string(body.size()) + "\r\n\r\n" + body;
    };
    const std::string uri = core::path_to_uri(file.string());
    // 回复 initialize 请求
    push_msg("{\"jsonrpc\":\"2.0\",\"id\":1,\"result\":{\"capabilities\":{}}}");
    cpp_lsp.pump();
    ws.lsp_tick();
    // 1) Cmd/Ctrl + Hover 在 helper_fn 上应高亮下划线并切手型光标 (4)
    const double sym_x = 288 + 64 + 14 + 7 * 9;
    const double sym_y = 86 + 6 + 10;
    ws.set_nav_mod(true);
    ws.mouse_move(sym_x, sym_y);
    check(last_cur == 4, "Cmd/Ctrl 悬停函数符号切手型光标 4");
    // 2) Cmd/Ctrl + 点击声明处 -> definition 命中自身 -> 自动查 references 并弹出 RefPopup -> 回车跳转
    ws.mouse_down(sym_x, sym_y, false, false, true, false);
    const auto reply_next_id = [&](const std::string& result_json) {
      const size_t p = tr->outgoing.rfind("\"id\":");
      if (p == std::string::npos) return;
      const int id = std::atoi(tr->outgoing.c_str() + p + 5);
      push_msg("{\"jsonrpc\":\"2.0\",\"id\":" + std::to_string(id) + ",\"result\":" +
               result_json + "}");
    };
    reply_next_id("[{\"uri\":\"" + uri +
                  "\",\"range\":{\"start\":{\"line\":0,\"character\":5},"
                  "\"end\":{\"line\":0,\"character\":14}}}]");
    cpp_lsp.pump();
    ws.lsp_tick();
    reply_next_id("[{\"uri\":\"" + uri +
                  "\",\"range\":{\"start\":{\"line\":0,\"character\":5},"
                  "\"end\":{\"line\":0,\"character\":14}}},"
                  "{\"uri\":\"" + uri +
                  "\",\"range\":{\"start\":{\"line\":4,\"character\":2},"
                  "\"end\":{\"line\":4,\"character\":11}}}]");
    cpp_lsp.pump();
    ws.lsp_tick();
    ui::KeyEvent down;
    down.key = ui::Key::Down;
    ws.key(down);
    ui::KeyEvent enter;
    enter.key = ui::Key::Enter;
    ws.key(enter);
    const size_t line5_off = src_text.find("  helper_fn();");
    check(line5_off != std::string::npos && ws.caret_offset() >= line5_off,
          "Cmd/Ctrl 点击声明弹出 RefPopup 并可跳转到第 5 行调用处");

    // 3) 统一 Z 序分层与指针裁决回归：
    //    - 编辑区正文为 I-beam(3)，行号槽为 Arrow(0)，命令面板输入区为 I-beam(3)/列表为 Arrow(0)
    //    - RemotePanel / SearchView 内右键绝不能泄漏出 Explorer 的“新建文件”菜单
    ws.set_nav_mod(false);
    ws.mouse_move(sym_x, sym_y);
    check(last_cur == 3, "悬停代码正文区切换为 I-beam 光标 3");
    ws.mouse_move(288 + 12, sym_y);
    check(last_cur == 0, "悬停行号槽切回箭头光标 0");
    ui::KeyEvent open_cmd;
    open_cmd.ctrl = true;
    open_cmd.shift = true;
    open_cmd.code = 'p';
    ws.key(open_cmd);
    ws.mouse_move(600, 180);
    check(last_cur == 0, "命令面板列表遮挡编辑区时使用箭头光标 0 而非底部 I-beam");
    ws.mouse_move(600, 90);
    check(last_cur == 3, "命令面板输入区使用 I-beam 光标 3");
    ui::KeyEvent esc;
    esc.key = ui::Key::Escape;
    ws.key(esc);
    // 打开 RemotePanel 并右键，绝不弹出 Explorer 的“新建文件”
    ws.mouse_down(24, 30 + 8 + 5 * 46 + 20, false);
    ws.right_click(120, 120);
    cairo_surface_t* csurf = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, 1200, 800);
    cairo_t* ccr = cairo_create(csurf);
    ui::CairoPainter cp(ccr, 1200, 800, 15);
    ws.draw(cp);
    cairo_destroy(ccr);
    cairo_surface_destroy(csurf);
    // 再切换到 Search 侧栏右键，确认也不会落到 Explorer 菜单
    ws.mouse_down(24, 30 + 8 + 1 * 46 + 20, false);
    ws.right_click(120, 200);
    check(last_cur == 0, "在侧栏上方右键/悬停保持合法光标状态且不穿透至资源管理器");
  }

  // DiffView 正文 I-beam 光标、Ctrl+悬停下划线手型与 Ctrl+点击跳转定义
  {
    const fs::path proj = temp.path / "diff-nav";
    fs::create_directories(proj);
    const fs::path old_file = proj / "old.cpp";
    const fs::path new_file = proj / "new.cpp";
    const fs::path target_file = proj / "target.cpp";
    write_file(old_file, "void caller() {\n  old_call();\n}\n");
    write_file(new_file, "void caller() {\n  helper_fn();\n}\n");
    std::string target_src;
    for (int i = 0; i < 80; ++i) {
      if (i == 40)
        target_src += "void helper_fn() {\n";
      else if (i == 41)
        target_src += "  int x = 1;\n";
      else if (i == 42)
        target_src += "}\n";
      else
        target_src += "int line_" + std::to_string(i) + " = " + std::to_string(i) + ";\n";
    }
    write_file(target_file, target_src);
    ui::Workspace ws(ui::resolve_theme("Quanta Light"));
    int last_cur = 0;
    ws.on_cursor = [&](int c) { last_cur = c; };
    core::LspClient cpp_lsp;
    auto transport = std::make_unique<ScriptedTransport>();
    ScriptedTransport* tr = transport.get();
    cpp_lsp.attach(std::move(transport));
    ws.set_lsp_servers(&cpp_lsp, nullptr);
    ws.resize(1200, 800);
    ws.set_metrics(8, 16, 20, 15);
    ws.open_folder(proj.string());
    ws.open_path(new_file.string());
    ws.lsp_tick();
    auto push_msg = [&](const std::string& body) {
      tr->incoming += "Content-Length: " + std::to_string(body.size()) + "\r\n\r\n" + body;
    };
    push_msg("{\"jsonrpc\":\"2.0\",\"id\":1,\"result\":{\"capabilities\":{}}}");
    cpp_lsp.pump();
    ws.lsp_tick();
    ws.compare_files(old_file.string(), new_file.string());
    ws.lsp_tick();
    PositionPainter p_diff;
    ws.draw(p_diff);
    double tx = -1;
    double ty = -1;
    for (const auto& e : p_diff.entries) {
      if (e.text == "helper_fn") {
        tx = e.x;
        ty = e.baseline;
        break;
      }
    }
    check(tx > 0, "DiffView 对比正常绘制出可悬停的符号文本");
    ui::KeyEvent diff_find;
    diff_find.ctrl = true;
    diff_find.code = 'f';
    ws.key(diff_find);
    ws.text("helper_fn");
    PositionPainter p_find;
    ws.draw(p_find);
    check(painter_has_text(p_find, "1/1"), "DiffView 中 Ctrl+F 可打开查找栏并显示命中计数");
    ui::KeyEvent enter_find;
    enter_find.key = ui::Key::Enter;
    ws.key(enter_find);
    PositionPainter p_find2;
    ws.draw(p_find2);
    check(painter_has_text(p_find2, "1/1"), "DiffView 查找回车可在命中间循环导航");
    ui::KeyEvent esc_find;
    esc_find.key = ui::Key::Escape;
    ws.key(esc_find);
    PositionPainter p_after_find;
    ws.draw(p_after_find);
    check(ws.title().find("old.cpp") != std::string::npos &&
              !painter_has_text(p_after_find, "1/1"),
          "DiffView 查找栏按 Esc 只关闭查找而不关闭对比标签");
    ws.mouse_move(tx - 6, ty - 7);
    check(last_cur == 3, "DiffView 正文悬停显示 I-beam 文本光标 3");
    ws.mouse_move(tx + 5, ty - 7);
    check(last_cur == 3, "DiffView 鼠标瞄准函数符号自动出现下划线但仍保持 I-beam 光标 3");
    ws.set_nav_mod(true);
    ws.mouse_move(tx + 5, ty - 7);
    check(last_cur == 4, "DiffView 中按住 Ctrl 悬停函数符号切手型光标 4");
    tr->outgoing.clear();
    ws.mouse_down(tx + 5, ty - 7, false, false, true, false);
    check(tr->outgoing.find("textDocument/definition") != std::string::npos,
          "DiffView 中 Ctrl+点击函数符号发送转到定义请求");
    const size_t id_pos = tr->outgoing.rfind("\"id\":");
    if (id_pos != std::string::npos) {
      const int id = std::atoi(tr->outgoing.c_str() + id_pos + 5);
      const std::string target_uri = core::path_to_uri(target_file.string());
      push_msg("{\"jsonrpc\":\"2.0\",\"id\":" + std::to_string(id) +
               ",\"result\":[{\"uri\":\"" + target_uri +
               "\",\"range\":{\"start\":{\"line\":40,\"character\":5},"
               "\"end\":{\"line\":40,\"character\":14}}}]}");
      cpp_lsp.pump();
      ws.lsp_tick();
    }
    check(ws.title().find("target.cpp") != std::string::npos,
          "DiffView Ctrl+点击函数符号跳转到定义所在文件");
    const double jump_scroll = ws.active_scroll_pos();
    check(jump_scroll > 15.0 && jump_scroll < 40.0,
          "DiffView 跳转到定义后目标行位于视口垂直居中位置");
    ws.set_nav_mod(false);
  }

  // 远端 SSH 模式：滚动侧边栏 10 帧期间，draw() 不得对任何远端路径发 stat RPC（避免卡死）。
  {
    struct CountingRemoteVfs final : core::Vfs {
      int stat_calls = 0;
      bool is_remote() const override { return true; }
      std::string target_label() const override { return "ssh://u@test"; }
      std::string home_dir() override { return "/home/u"; }
      std::string join_path(const std::string& a, const std::string& b) override {
        return core::posix_join(a, b);
      }
      std::string parent_path(const std::string& p) override { return core::posix_parent(p); }
      std::string filename(const std::string& p) override { return core::posix_filename(p); }
      std::string normalize_path(const std::string& p, const std::string& base = "") override {
        return core::posix_normalize(p, base);
      }
      std::string relative_path(const std::string& full, const std::string& root) override {
        return core::posix_relative(full, root);
      }
      bool same_path(const std::string& a, const std::string& b) override {
        return core::posix_normalize(a) == core::posix_normalize(b);
      }
      bool path_inside(const std::string& child, const std::string& root) override {
        return core::posix_path_inside(child, root);
      }
      std::string path_to_uri(const std::string& path) override {
        return core::posix_path_to_uri(path);
      }
      std::string uri_to_path(const std::string& uri) override {
        return core::posix_uri_to_path(uri);
      }
      core::FileStat stat(const std::string& path) override {
        ++stat_calls;
        core::FileStat s;
        if (path == "/home/u/proj" || path == "/home/u/proj/a" || path == "/home/u/proj/a/b") {
          s.exists = true;
          s.is_dir = true;
        } else if (path.rfind("/home/u/proj/a/b/f", 0) == 0) {
          s.exists = true;
          s.is_regular = true;
          s.size = 12;
        }
        return s;
      }
      bool read_file(const std::string& path, std::string& out, std::string* = nullptr) override {
        if (path.rfind("/home/u/proj/a/b/f", 0) == 0) {
          out = "int x = 1;\n";
          return true;
        }
        return false;
      }
      bool write_file_atomic(const std::string&, std::string_view,
                             std::string* = nullptr) override {
        return false;
      }
      bool mkdir_p(const std::string&) override { return false; }
      bool remove_file(const std::string&) override { return false; }
      bool remove_tree(const std::string&) override { return false; }
      bool rename_path(const std::string&, const std::string&) override { return false; }
      bool copy_tree(const std::string&, const std::string&) override { return false; }
      std::vector<core::DirEntry> list_dir(const std::string& dir) override {
        std::vector<core::DirEntry> out;
        if (dir == "/home/u/proj") {
          out.push_back({"a", true});
        } else if (dir == "/home/u/proj/a") {
          out.push_back({"b", true});
        } else if (dir == "/home/u/proj/a/b") {
          for (int i = 0; i < 60; ++i)
            out.push_back({"f" + std::to_string(i) + ".cpp", false});
        }
        return out;
      }
    };
    CountingRemoteVfs rvfs;
    ui::Workspace rws(ui::resolve_theme("Quanta Dark"));
    rws.set_vfs(&rvfs);
    rws.resize(1280, 860);
    rws.set_metrics(8, 16, 20, 15);
    rws.open_folder("/home/u/proj");
    rws.open_path("/home/u/proj/a/b/f0.cpp");
    PositionPainter rp;
    rws.draw(rp);  // 首帧刷新允许初始化 status bar
    rvfs.stat_calls = 0;
    for (int i = 0; i < 10; ++i) {
      rws.scroll_at(150, 300, 1.5, false, false);
      ui::FrameUpdate upd;
      rws.draw_retained(rp, upd);
    }
    check(rvfs.stat_calls == 0, "远端 SSH 模式滚动侧边栏不触发任何 per-frame stat RPC");

    // 回归：远端 SSH 下 draw() / force_disk_refresh() / disk_tick() 绝不在 UI 主线程同步发 git_run_ 或 stat/list_dir RPC。
    const std::thread::id ui_tid = std::this_thread::get_id();
    std::atomic<bool> git_on_ui{false};
    std::atomic<bool> probe_on_ui{false};
    std::atomic<int> probe_calls{0};
    rws.set_git_runner([&](const std::string& cmd) -> std::string {
      if (std::this_thread::get_id() == ui_tid) git_on_ui.store(true);
      if (cmd.find(" log ") != std::string::npos) return "deadbeef\t2026-12-17\tasync ok\n";
      return {};
    });
    rws.remote_disk_probe = [&](const std::vector<std::string>& dirs,
                                const std::vector<std::string>& files,
                                std::map<std::string, std::vector<core::DirEntry>>& dirs_out,
                                std::map<std::string, core::FileStat>& files_out) {
      if (std::this_thread::get_id() == ui_tid) probe_on_ui.store(true);
      probe_calls.fetch_add(1);
      for (const std::string& d : dirs) dirs_out[d] = rvfs.list_dir(d);
      for (const std::string& f : files) files_out[f] = rvfs.stat(f);
      return true;
    };
    rws.open_path("/home/u/proj/a/b/f1.cpp");
    rws.draw(rp);
    rws.force_disk_refresh();
    rvfs.stat_calls = 0;
    rws.disk_tick();
    check(!git_on_ui.load() && !probe_on_ui.load() && rvfs.stat_calls == 0,
          "远端 SSH 下 draw()/force_disk_refresh()/disk_tick() 绝不在主线程同步发起 git 或 stat/list_dir RPC");
    // 等待异步 timeline & remote_disk_probe 完成并轮询落地
    for (int i = 0; i < 200; ++i) {
      if (rws.poll_timeline()) break;
      std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    PositionPainter rp_tl;
    rws.draw(rp_tl);
    const bool saw_async_tl = std::any_of(rp_tl.entries.begin(), rp_tl.entries.end(), [](const auto& e) {
      return e.text.find("deadbeef") != std::string::npos;
    });
    check(saw_async_tl, "远端 SSH 下时间线 git log 在后台线程完成后正确异步刷新到侧边栏");
  }

  // 分区域保留绘制与 SurfaceHost 2x Retina 交换链逐像素等价回归：
  {
    TempDir reg_temp;
    const fs::path reg_dir = reg_temp.path / "region_backbone";
    fs::create_directories(reg_dir);
    std::string code;
    code += "int outer_loop(int n) {\n";
    for (int i = 0; i < 160; ++i) {
      code += "  int v" + std::to_string(i) + " = n + " + std::to_string(i) + ";\n";
    }
    code += "  return n;\n}\n";
    const fs::path code_path = reg_dir / "main.cpp";
    write_file(code_path, code);
    for (int i = 0; i < 50; ++i) {
      write_file(reg_dir / ("file_" + std::to_string(i) + ".txt"), "hello\n");
    }

    // 1) Workspace 分区域保留绘制隔离：滚侧栏只画侧栏；打字/移光标不陪跑重画侧栏
    ui::Workspace ws_reg(ui::resolve_theme("Quanta Dark"));
    ws_reg.set_smooth_scroll_default(false);
    ws_reg.resize(1280, 860);
    ws_reg.open_folder(reg_dir.string());
    ws_reg.open_path(code_path.string());
    cairo_surface_t* s_reg = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, 1280, 860);
    cairo_t* cr_reg = cairo_create(s_reg);
    ui::CairoPainter p_reg(cr_reg, 1280, 860, 15.0);
    ws_reg.set_metrics(p_reg.advance(), p_reg.advance_wide(), p_reg.line_height(),
                       p_reg.ascent());
    ws_reg.resize(1280, 860);

    ui::FrameUpdate upd;
    check(ws_reg.draw_retained(p_reg, upd) && !upd.empty(), "分区域保留绘制首帧正常");

    ws_reg.scroll_at(150, 300, 2.0, false, false);
    check(ws_reg.draw_retained(p_reg, upd) && upd.bounds.right() <= 300.0 && !upd.has_scroll,
          "滚动侧边栏只重绘侧边栏矩形，不重画编辑器正文");

    ws_reg.mouse_move(700, 300);
    ws_reg.draw_retained(p_reg, upd);
    ws_reg.text("x");
    check(ws_reg.draw_retained(p_reg, upd) && !upd.empty(), "编辑器打字触发局部保留绘制");
    bool touched_sidebar = false;
    for (const ui::Rect& dr : upd.dirty_rects) {
      if (dr.x < 288.0 && dr.y >= 30.0 && dr.bottom() <= 834.0 && dr.right() > 48.0) {
        touched_sidebar = true;
      }
    }
    check(!touched_sidebar, "编辑器打字不再陪跑重画资源管理器侧边栏");

    ui::KeyEvent down_ev;
    down_ev.key = ui::Key::Down;
    ws_reg.key(down_ev);
    check(ws_reg.draw_retained(p_reg, upd) && !upd.empty(), "编辑器移动光标触发局部保留绘制");
    touched_sidebar = false;
    for (const ui::Rect& dr : upd.dirty_rects) {
      if (dr.x < 288.0 && dr.y >= 30.0 && dr.bottom() <= 834.0 && dr.right() > 48.0) {
        touched_sidebar = true;
      }
    }
    check(!touched_sidebar, "编辑器移动光标不再陪跑重画侧边栏");

    ws_reg.scroll_at(700, 300, 0.001, false, false);
    check(!ws_reg.draw_retained(p_reg, upd) && upd.empty(),
          "亚像素滚动未跨整像素边界时 draw_retained 严格跳过");

    cairo_destroy(cr_reg);
    cairo_surface_destroy(s_reg);

    // 2) SurfaceHost 2 槽交换链 + 2x Retina 单趟 scroll_copy 逐像素等价验证
    class MemSwapchainBackend final : public platform::RenderSurfaceBackend {
     public:
      const char* name() const override { return "mem_swapchain"; }
      int max_slots() const override { return 2; }
      bool ensure_buffers(int width, int height, double scale) override {
        teardown_buffers();
        const int pw = static_cast<int>(std::lround(width * scale));
        const int ph = static_cast<int>(std::lround(height * scale));
        for (int i = 0; i < 2; ++i) {
          surf_[i] = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, pw, ph);
          cairo_surface_set_device_scale(surf_[i], scale, scale);
        }
        return true;
      }
      void teardown_buffers() override {
        for (int i = 0; i < 2; ++i) {
          if (surf_[i]) {
            cairo_surface_destroy(surf_[i]);
            surf_[i] = nullptr;
          }
        }
      }
      int acquire_back_slot(int front_idx) override { return front_idx == 0 ? 1 : 0; }
      cairo_surface_t* slot_surface(int idx) override {
        return (idx >= 0 && idx < 2) ? surf_[idx] : nullptr;
      }
      void present(int slot_idx, const ui::FrameUpdate& update, uint64_t& blit_count,
                   uint64_t& upload_pixels, ui::Rect& last_rect) override {
        front_ = slot_idx;
        ++blit_count;
        last_rect = update.bounds;
        upload_pixels += static_cast<uint64_t>(update.bounds.w * update.bounds.h);
      }
      int front_ = 0;
      cairo_surface_t* surf_[2]{nullptr, nullptr};
    };

    ui::Workspace ws_swap(ui::resolve_theme("Quanta Dark"));
    ws_swap.set_smooth_scroll_default(false);
    ws_swap.resize(1100, 720);
    ws_swap.open_folder(reg_dir.string());
    ws_swap.open_path(code_path.string());

    platform::SurfaceHost host;
    auto backend_uptr = std::make_unique<MemSwapchainBackend>();
    MemSwapchainBackend* backend = backend_uptr.get();
    host.set_backend(std::move(backend_uptr));
    bool recreated = false;
    check(host.ensure_device(&ws_swap, 1100, 720, 2.0, recreated) && recreated,
          "SurfaceHost 2x Retina 双缓冲初始化成功");
    bool presented = false;
    check(host.render_and_present(ws_swap, 1100, 720, 2.0, presented) && presented,
          "SurfaceHost 首帧提交成功");

    auto verify_swap_eq = [&](const char* label) {
      cairo_surface_t* got = backend->slot_surface(backend->front_);
      cairo_surface_flush(got);
      const int pw = cairo_image_surface_get_width(got);
      const int ph = cairo_image_surface_get_height(got);
      cairo_surface_t* ref = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, pw, ph);
      cairo_surface_set_device_scale(ref, 2.0, 2.0);
      cairo_t* cr_ref = cairo_create(ref);
      ui::CairoPainter p_ref(cr_ref, 1100, 720, ws_swap.font_px(), ws_swap.glyph_mode());
      ws_swap.invalidate_all();
      ws_swap.draw(p_ref);
      cairo_surface_flush(ref);

      const unsigned char* a = cairo_image_surface_get_data(got);
      const unsigned char* b = cairo_image_surface_get_data(ref);
      const int sa = cairo_image_surface_get_stride(got);
      const int sb = cairo_image_surface_get_stride(ref);
      int diffs = 0;
      for (int y = 0; y < ph; ++y) {
        if (std::memcmp(a + static_cast<size_t>(y) * sa, b + static_cast<size_t>(y) * sb,
                        static_cast<size_t>(pw) * 4) != 0) {
          ++diffs;
        }
      }
      cairo_destroy(cr_ref);
      cairo_surface_destroy(ref);
      check(diffs == 0, label);
    };

    const double steps[] = {1.3, 2.4, 3.0, -2.5, -1.7, 4.2, -2.1};
    for (double d : steps) {
      ws_swap.scroll_at(700, 300, d, false, false);
      host.render_and_present(ws_swap, 1100, 720, 2.0, presented);
      check(presented, "SurfaceHost 2x Retina 滚动帧正常提交");
    }
    verify_swap_eq("SurfaceHost 2 槽交换链单趟 scroll_copy 连续滚屏后与整帧重绘逐像素完全一致");

    ws_swap.scroll_at(150, 300, 1.5, false, false);
    host.render_and_present(ws_swap, 1100, 720, 2.0, presented);
    check(presented, "SurfaceHost 侧栏局部滚动帧正常提交");
    verify_swap_eq("SurfaceHost 侧栏局部重绘后与整帧重绘逐像素完全一致");

    ws_swap.mouse_move(700, 300);
    ws_swap.text("y");
    host.render_and_present(ws_swap, 1100, 720, 2.0, presented);
    check(presented, "SurfaceHost 编辑打字局部重绘正常提交");
    verify_swap_eq("SurfaceHost 编辑打字局部重绘后与整帧重绘逐像素完全一致");

    ws_swap.scroll_at(700, 300, 0.001, false, false);
    host.render_and_present(ws_swap, 1100, 720, 2.0, presented);
    check(!presented, "SurfaceHost 亚像素零位移不触发多余槽位交换");
  }

  // 3) 文件浏览器进入空标签工作区（tabs_.empty()）后，侧栏/活动栏/状态栏悬停高亮必须持续有效，
  //    且 P1/P2 Remote SSH 菜单不出现冗余说明小字与重复入口，OpenSSH @ 告警框正确提取正文。
  {
    TempDir h_temp;
    const fs::path h_dir = h_temp.path / "hover_empty_tabs";
    fs::create_directories(h_dir);
    write_file(h_dir / "alpha.cpp", "int main() { return 0; }\n");
    write_file(h_dir / "beta.cpp", "int f() { return 1; }\n");

    ui::Workspace ws_hov(ui::resolve_theme("Quanta Dark"));
    ws_hov.resize(1280, 860);
    ws_hov.set_metrics(8, 16, 20, 15);
    ws_hov.open_folder(h_dir.string());
    // 模拟从自绘 FileDialog 选择目录进入工作区（无打开标签，tabs_.empty() == true）
    ws_hov.show_open_folder();
    ui::KeyEvent enter_ev;
    enter_ev.key = ui::Key::Enter;
    ws_hov.key(enter_ev);
    cairo_surface_t* sh = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, 1280, 860);
    cairo_t* crh = cairo_create(sh);
    ui::CairoPainter ph(crh, 1280, 860, 15.0);
    ui::FrameUpdate hupd;
    ws_hov.draw_retained(ph, hupd);

    // 悬停到资源管理器某一行：必须触发侧栏局部重绘而非被 tabs_.empty() 提前 return 吞掉
    ws_hov.poll_scm();
    ws_hov.draw_retained(ph, hupd);
    ws_hov.mouse_move(140, 100);
    check(ws_hov.take_move_redraw(), "无打开标签时悬停资源管理器行仍触发 hover 重绘");
    check(ws_hov.draw_retained(ph, hupd) && hupd.bounds.right() <= 300.0,
          "无打开标签时侧栏 hover 局部重绘生效");

    // 移出侧栏进入编辑区：必须触发侧栏清除残影
    ws_hov.mouse_move(700, 300);
    check(ws_hov.take_move_redraw(), "无打开标签时指针离开侧栏触发清除 hover 重绘");

    // 悬停到活动栏图标：必须触发重绘
    ws_hov.mouse_move(24, 100);
    check(ws_hov.take_move_redraw(), "无打开标签时悬停活动栏仍触发 hover 重绘");

    cairo_destroy(crh);
    cairo_surface_destroy(sh);

    // 验证 Remote SSH 菜单 P1 无冗余说明小字，且 P2 连接态只保留端口转发与切回本地
    platform::HostServices hsvc;
    platform::open_remote_menu(ws_hov, hsvc);
    PositionPainter pp_p1;
    ws_hov.draw(pp_p1);
    check(!painter_has_text(pp_p1, "连接后选择远端") &&
              !painter_has_text(pp_p1, "像 VS Code 一样") &&
              !painter_has_text(pp_p1, "例如 alice@devbox") &&
              !painter_has_text(pp_p1, "最近目录:"),
          "Remote SSH P1 菜单不包含右侧说明性小字");

    // 4) 切到没有 state.json 的新工程时不得残留上一个工程的 session_files_（避免别名/工程切换串文件），
    //    且非 Git 目录收到 fatal: not a git repository 时 SCM 面板不得误报 f/a 文件项。
    const fs::path proj_a = h_temp.path / "lob_research";
    const fs::path proj_b = h_temp.path / "dashboard";
    fs::create_directories(proj_a);
    fs::create_directories(proj_b);
    const fs::path file_a = proj_a / "result_log.h";
    write_file(file_a, "#pragma once\n");
    write_file(proj_b / "main.py", "print(1)\n");

    ui::Workspace ws_sw(ui::resolve_theme("Quanta Dark"));
    ws_sw.resize(1280, 860);
    ws_sw.set_metrics(8, 16, 20, 15);
    ws_sw.open_folder(proj_a.string());
    ws_sw.open_or_focus(file_a.string());
    ws_sw.save_settings();
    // 重新加载一次 proj_a 让 session_files_ 驻留在内存中，再切到全新 proj_b 并 restore_session
    ws_sw.open_folder(proj_a.string());
    ws_sw.reset_for_remote_switch(proj_b.string());
    ws_sw.restore_session();
    check(ws_sw.tab_count() == 0, "切到新工程时不得恢复上一个工程残留的 session 标签页");

    ws_sw.set_git_runner([](const std::string&) {
      return std::string("fatal: not a git repository (or any of the parent directories): .git\n");
    });
    PositionPainter pp_scm;
    ws_sw.draw(pp_scm);
    ws_sw.mouse_down(24, 153, false);
    ws_sw.scm_refresh();
    for (int i = 0; i < 40; ++i) {
      if (ws_sw.poll_scm()) break;
      std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    pp_scm = PositionPainter{};
    ws_sw.draw(pp_scm);
    check(painter_has_text(pp_scm, "当前目录未初始化 Git") &&
              !painter_has_text(pp_scm, "not a git repository"),
          "非 Git 目录不把 fatal 报错误显示为暂存/更改文件");

    // 5) SCM 暂存/取消暂存打勾必须乐观即时生效（0ms 进「暂存的更改」），且后台异步执行并触发 on_async_wake。
    const fs::path repo_stage = h_temp.path / "scm_optimistic";
    fs::create_directories(repo_stage);
    write_file(repo_stage / "index.ts", "export const x = 1;\n");
    std::atomic<bool> add_entered{false};
    std::atomic<bool> add_release{false};
    std::atomic<bool> staged_on_git{false};
    std::atomic<int> wake_hits{0};
    ui::Workspace ws_stage(ui::resolve_theme("Quanta Dark"));
    ws_stage.resize(1280, 860);
    ws_stage.set_metrics(8, 16, 20, 15);
    ws_stage.on_async_wake = [&] { ++wake_hits; };
    ws_stage.set_git_runner([&](const std::string& cmd) -> std::string {
      if (cmd.find(" add ") != std::string::npos) {
        add_entered = true;
        while (!add_release) std::this_thread::sleep_for(std::chrono::milliseconds(1));
        staged_on_git = true;
        return "";
      }
      return staged_on_git.load() ? std::string("## master\nM  index.ts\n")
                                  : std::string("## master\n M index.ts\n");
    });
    ws_stage.open_folder(repo_stage.string());
    PositionPainter pp_opt;
    ws_stage.draw(pp_opt);
    ws_stage.mouse_down(24, 153, false);
    for (int i = 0; i < 40 && ws_stage.scm_change_count() == 0; ++i) {
      ws_stage.poll_scm();
      std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    const auto t0 = std::chrono::steady_clock::now();
    ws_stage.scm_act("index.ts", false);
    const double act_ms =
        std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
    check(act_ms < 20.0, "SCM 打勾暂存不在 UI 线程同步阻塞");
    pp_opt = PositionPainter{};
    ws_stage.draw(pp_opt);
    check(painter_has_text(pp_opt, "暂存的更改") && !painter_has_text(pp_opt, "已暂存 0"),
          "SCM 打勾在同一帧内乐观进入「暂存的更改」");
    for (int i = 0; i < 200 && !add_entered; ++i) {
      ws_stage.poll_scm();
      std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
    const int wake_before = wake_hits.load();
    add_release = true;
    for (int i = 0; i < 200 && wake_hits.load() == wake_before; ++i) {
      std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
    check(add_entered.load() && wake_hits.load() > wake_before,
          "SCM 后台暂存完成后触发异步唤醒回调");
    ws_stage.poll_scm();

    // 6) DiffView 标签只由面包屑渲染一次标题（不重复两行），且 tab_wrap 关时标签保持舒适宽度横向滚动、开时多行折行。
    ui::Workspace ws_tabs(ui::resolve_theme("Quanta Light"));
    ws_tabs.resize(1000, 700);
    ws_tabs.set_metrics(8, 16, 20, 15);
    const fs::path tab_dir = h_temp.path / "tab_wrap_dir";
    fs::create_directories(tab_dir);
    for (int i = 0; i < 12; ++i) {
      const fs::path fp = tab_dir / ("module_long_name_" + std::to_string(i) + ".cpp");
      write_file(fp, "int v = " + std::to_string(i) + ";\n");
      ws_tabs.open_path(fp.string());
    }
    PositionPainter pp_tw;
    ws_tabs.draw(pp_tw);
    const double h_nowrap = ws_tabs.tab_bar_height();
    check(h_nowrap == 34.0, "默认不换行时标签栏保持单行高度 34px");
    // 滚轮横滚标签栏后不应挤扁标签，滚动位置可移动。
    ws_tabs.scroll_at(320, 42, -2.0, false, false);
    PositionPainter pp_scrolled;
    ws_tabs.draw(pp_scrolled);
    // 打开设置页并通过第 14 项（tab_wrap）开启标签栏自动换行
    ui::KeyEvent open_set;
    open_set.ctrl = true;
    open_set.code = ',';
    ws_tabs.key(open_set);
    ui::KeyEvent down_k;
    down_k.key = ui::Key::Down;
    for (int i = 0; i < 14; ++i) ws_tabs.key(down_k);
    ui::KeyEvent enter_k;
    enter_k.key = ui::Key::Enter;
    ws_tabs.key(enter_k);
    PositionPainter pp_wrapped;
    ws_tabs.draw(pp_wrapped);
    check(ws_tabs.tab_bar_height() > h_nowrap, "开启标签栏自动换行后 12 个标签折行并增高标签栏");
    ws_tabs.key(enter_k);  // 切回单行不换行

    const fs::path df_a = tab_dir / "module_long_name_0.cpp";
    const fs::path df_b = tab_dir / "module_long_name_1.cpp";
    ws_tabs.compare_files(df_a.string(), df_b.string());
    PositionPainter pp_diff;
    ws_tabs.draw(pp_diff);
    int diff_title_hits = 0;
    for (const auto& e : pp_diff.entries) {
      if (e.text.find("module_long_name_0.cpp ↔ module_long_name_1.cpp") != std::string::npos &&
          e.baseline > 64.0)
        ++diff_title_hits;
    }
    check(diff_title_hits == 1, "DiffView 对比仅在面包屑绘制一次，下方不再重复绘制标题行");

    // 悬停在 DiffView 代码正文空白处移动鼠标时不得触发整窗重绘（修复点击后移动鼠标卡顿）。
    cairo_surface_t* s_dv = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, 1000, 700);
    cairo_t* cr_dv = cairo_create(s_dv);
    ui::CairoPainter p_dv(cr_dv, 1000, 700, 15.0);
    ui::FrameUpdate dv_upd;
    ws_tabs.draw_retained(p_dv, dv_upd);
    ws_tabs.mouse_move(500, 300);
    ws_tabs.take_move_redraw();
    ws_tabs.mouse_move(510, 310);
    check(!ws_tabs.take_move_redraw(), "DiffView 正文区移动鼠标不触发无意义的整窗重绘");
    cairo_destroy(cr_dv);
    cairo_surface_destroy(s_dv);

    // 回归：设置页滚到底部后点击空白处，滚动位置必须保留而不能突然跳回顶部。
    ws_tabs.set_smooth_scroll_default(false);
    ws_tabs.key(open_set);
    PositionPainter pp_s0;
    ws_tabs.draw(pp_s0);
    ws_tabs.scroll_at(500, 400, 12.0, false, false);
    PositionPainter pp_s1;
    ws_tabs.draw(pp_s1);
    double y_before_click = -1.0;
    for (const auto& e : pp_s1.entries) {
      if (e.text == "标签栏自动换行") y_before_click = e.baseline;
    }
    ws_tabs.mouse_down(320, 400, false);  // 点击设置卡片左侧外空白处
    PositionPainter pp_s2;
    ws_tabs.draw(pp_s2);
    double y_after_click = -1.0;
    for (const auto& e : pp_s2.entries) {
      if (e.text == "标签栏自动换行") y_after_click = e.baseline;
    }
    check(y_before_click > 0.0 && std::abs(y_before_click - y_after_click) < 1.0,
          "设置页滚动后点击空白处不会跳回顶部");

    // 7) 保存文件、磁盘外部刷新、切换已打开标签都要同步触发 Git 行级差异与侧栏/SCM 状态刷新。
    const fs::path sync_repo = h_temp.path / "git_sync_repo";
    fs::create_directories(sync_repo);
    const fs::path sf1 = sync_repo / "f1.cpp";
    const fs::path sf2 = sync_repo / "f2.cpp";
    write_file(sf1, "int f1 = 1;\n");
    write_file(sf2, "int f2 = 2;\n");
    std::atomic<int> status_calls{0};
    std::atomic<int> diff_f1_calls{0};
    std::atomic<int> diff_f2_calls{0};
    ui::Workspace ws_sync(ui::resolve_theme("Quanta Dark"));
    ws_sync.resize(1280, 860);
    ws_sync.set_metrics(8, 16, 20, 15);
    ws_sync.set_git_runner([&](const std::string& cmd) -> std::string {
      if (cmd.find("status --porcelain") != std::string::npos) ++status_calls;
      if (cmd.find("diff -U0") != std::string::npos) {
        if (cmd.find("f1.cpp") != std::string::npos) ++diff_f1_calls;
        if (cmd.find("f2.cpp") != std::string::npos) ++diff_f2_calls;
      }
      return "## main\n";
    });
    ws_sync.open_folder(sync_repo.string());
    ws_sync.open_path(sf1.string());
    ws_sync.open_path(sf2.string());
    for (int i = 0; i < 40; ++i) {
      ws_sync.poll_scm();
      ws_sync.poll_git_marks();
      std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    const int st_before = status_calls.load();
    const int df1_before = diff_f1_calls.load();
    ui::KeyEvent prev_k;
    prev_k.ctrl = true;
    prev_k.key = ui::Key::PageUp;
    ws_sync.key(prev_k);  // 切回 f1.cpp
    for (int i = 0; i < 40 && diff_f1_calls.load() == df1_before; ++i) {
      ws_sync.poll_git_marks();
      std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    check(diff_f1_calls.load() > df1_before, "切回已打开标签页时自动刷新当前文件 Git 行级差异");
    ws_sync.text("// edit\n");
    ui::KeyEvent save_k;
    save_k.ctrl = true;
    save_k.code = 's';
    ws_sync.key(save_k);
    for (int i = 0; i < 40 && status_calls.load() == st_before; ++i) {
      ws_sync.poll_scm();
      std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    check(status_calls.load() > st_before, "保存文件时同步刷新侧栏与 SCM Git 状态");

    // 8) 底部终端开启时：设置页与右侧 IPython 面板滚动不被 can_term_incremental 吞掉；IPython Cmd+V 正常粘贴；
    //    Sidebar 自动向祖先目录聚合 Git 修饰符并画圆点，且远端 Vfs 能安装 IPython 桥接脚本。
    {
      ui::Workspace ws_scroll_fix(ui::resolve_theme("Spyder"));
      MemoryClipboard clip_ipy;
      ws_scroll_fix.set_clipboard(&clip_ipy);
      ws_scroll_fix.tool_checker = [](const std::string& cmd) {
        return cmd.find("IPython") != std::string::npos;
      };
      ws_scroll_fix.resize(1280, 760);
      ws_scroll_fix.set_metrics(8, 16, 20, 15);
      ws_scroll_fix.show_settings();
      ws_scroll_fix.toggle_terminal();
      ws_scroll_fix.toggle_ipython_panel();
      {
        std::string idir, icmd;
        ws_scroll_fix.ipython_wants_start(idir, icmd);
      }
      cairo_surface_t* sf = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, 1280, 760);
      cairo_t* crf = cairo_create(sf);
      ui::CairoPainter cpf(crf, 1280, 760, 15);
      ui::FrameUpdate fu;
      ws_scroll_fix.draw_retained(cpf, fu);  // 先稳定首帧 drawn_state_
      const double set_before = ws_scroll_fix.active_scroll_pos();
      ws_scroll_fix.scroll_at(500, 260, 3.0);
      const bool drew_settings = ws_scroll_fix.draw_retained(cpf, fu);
      check(drew_settings && ws_scroll_fix.active_scroll_pos() > set_before,
            "底部终端显示时滚动设置页不会被增量终端分支吞掉并流畅滚动");

      // IPython 面板聚焦时支持 Cmd+V / Cmd+C，且在底部终端打开时滚轮能触发重绘。
      ws_scroll_fix.ipython_set_running(true);
      std::string dummy_in;
      ws_scroll_fix.ipython_take_input(dummy_in);
      const ui::Rect ipy_cons = ws_scroll_fix.ipython_console_rect();
      ws_scroll_fix.mouse_down(ipy_cons.x + 30, ipy_cons.y + 30, false);
      ws_scroll_fix.mouse_up(ipy_cons.x + 30, ipy_cons.y + 30);
      clip_ipy.value = "a = 123";
      ui::KeyEvent cmd_v;
      cmd_v.super = true;
      cmd_v.code = 'v';
      ws_scroll_fix.key(cmd_v);
      std::string pasted_ipy;
      check(ws_scroll_fix.ipython_take_input(pasted_ipy) && pasted_ipy == "a = 123",
            "IPython 控制台在 macOS 下支持 Cmd+V 粘贴");
      for (int ln = 0; ln < 60; ++ln)
        ws_scroll_fix.ipython_feed("line " + std::to_string(ln) + "\r\n");
      ws_scroll_fix.draw_retained(cpf, fu);
      ws_scroll_fix.scroll_at(ipy_cons.x + 30, ipy_cons.y + 30, -3.0);
      const bool drew_ipy_scroll = ws_scroll_fix.draw_retained(cpf, fu);
      check(drew_ipy_scroll, "底部终端显示时滚动 IPython 控制台不被增量终端分支拦截");

      // 同时后台终端 PTY 收到输出且设置页滚动时，同一帧内两个区域都能正常刷新而不互相吞掉。
      ws_scroll_fix.draw_retained(cpf, fu);
      ws_scroll_fix.term_feed(0, "BG_PTY_MSG\r\n");
      ws_scroll_fix.scroll_at(500, 260, 2.0);
      const bool drew_both = ws_scroll_fix.draw_retained(cpf, fu);
      check(drew_both && fu.dirty_rects.size() >= 2 && fu.bounds.h < 760.0,
            "设置页滚动与后台终端 PTY 输出同帧发生时均独立重绘互不遮蔽");

      // 打开 Diff 虚拟标签页在底部终端显示时滚动同样走区域自报版本号。
      const fs::path diff_a = h_temp.path / "diff_scroll_a.cpp";
      const fs::path diff_b = h_temp.path / "diff_scroll_b.cpp";
      std::string long_a, long_b;
      for (int li = 0; li < 120; ++li) {
        long_a += "int a" + std::to_string(li) + " = 0;\n";
        long_b += "int a" + std::to_string(li) + " = 1;\n";
      }
      write_file(diff_a, long_a);
      write_file(diff_b, long_b);
      ws_scroll_fix.compare_files(core::from_path(diff_a), core::from_path(diff_b));
      ws_scroll_fix.draw_retained(cpf, fu);
      const double diff_before = ws_scroll_fix.active_scroll_pos();
      ws_scroll_fix.scroll_at(500, 260, 4.0);
      const bool drew_diff_scroll = ws_scroll_fix.draw_retained(cpf, fu);
      check(drew_diff_scroll && ws_scroll_fix.active_scroll_pos() > diff_before &&
                fu.bounds.h < 760.0,
            "底部终端显示时滚动 Diff 视图同样触发区域重绘");

      cairo_destroy(crf);
      cairo_surface_destroy(sf);
    }
    {
      // 命令面板打开且鼠标停在命令面板上方时，即使鼠标静止超过 600ms 也不触发隐藏编辑器的 LSP 悬停提示或压在面板上方。
      const fs::path cpp_hover = h_temp.path / "hover_layer.cpp";
      write_file(cpp_hover, "#include \"demo.h\"\nint alpha_sym = 1;\n");
      int hover_requests = 0;
      struct HoverLspTransport final : core::LspTransport {
        int* count = nullptr;
        bool up = false;
        std::string incoming;
        std::string outgoing;
        explicit HoverLspTransport(int* c) : count(c) {}
        bool start(const std::string&, const std::string&) override {
          up = true;
          return true;
        }
        void write(std::string_view data) override {
          incoming.append(data);
          for (;;) {
            const size_t sep = incoming.find("\r\n\r\n");
            if (sep == std::string::npos) break;
            const size_t cl = incoming.find("Content-Length:");
            if (cl == std::string::npos || cl > sep) break;
            const int len = std::stoi(incoming.substr(cl + 15, sep - (cl + 15)));
            if (incoming.size() < sep + 4 + static_cast<size_t>(len)) break;
            const std::string body = incoming.substr(sep + 4, static_cast<size_t>(len));
            incoming.erase(0, sep + 4 + static_cast<size_t>(len));
            const core::Json msg = core::Json::parse(body);
            const core::Json* mp = msg.find("method");
            const core::Json* ip = msg.find("id");
            const std::string method = (mp && mp->is_string()) ? mp->str() : std::string{};
            if (ip && ip->is_number()) {
              const int id = static_cast<int>(ip->number());
              std::string res = "{}";
              if (method == "initialize") {
                res = R"({"capabilities":{"hoverProvider":true}})";
              } else if (method == "textDocument/hover") {
                if (count) ++(*count);
                res = R"({"contents":"SHOULD_NOT_APPEAR"})";
              }
              const std::string payload =
                  "{\"jsonrpc\":\"2.0\",\"id\":" + std::to_string(id) + ",\"result\":" + res + "}";
              outgoing += "Content-Length: " + std::to_string(payload.size()) + "\r\n\r\n" +
                          payload;
            }
          }
        }
        std::string read_available() override {
          std::string out = std::move(outgoing);
          outgoing.clear();
          return out;
        }
        int fd() const override { return -1; }
        bool alive() const override { return up; }
        void stop() override { up = false; }
      };
      core::LspClient lsp_hover;
      lsp_hover.attach(std::make_unique<HoverLspTransport>(&hover_requests));
      ui::Workspace ws_hov(ui::resolve_theme("Quanta Light"));
      ws_hov.set_metrics(8, 16, 20, 15);
      ws_hov.resize(1280, 800);
      ws_hov.set_lsp_servers(&lsp_hover, nullptr);
      ws_hov.open_folder(core::from_path(h_temp.path));
      ws_hov.open_path(core::from_path(cpp_hover));
      for (int i = 0; i < 10 && !lsp_hover.running(); ++i) {
        lsp_hover.pump();
        ws_hov.lsp_tick();
      }
      PositionPainter pp_init;
      ws_hov.draw(pp_init);
      ws_hov.lsp_tick();
      // 打开命令面板并把鼠标移动到命令面板内（下方对应行正好是代码行）
      ui::KeyEvent palette_key;
      palette_key.ctrl = true;
      palette_key.shift = true;
      palette_key.code = 'p';
      ws_hov.key(palette_key);
      ws_hov.mouse_move(520, 190);
      std::this_thread::sleep_for(std::chrono::milliseconds(1600));
      ws_hov.lsp_tick();
      lsp_hover.pump();
      PositionPainter pp_hov;
      ws_hov.draw(pp_hov);
      const bool leaked_hover = std::any_of(
          pp_hov.entries.begin(), pp_hov.entries.end(),
          [](const auto& e) { return e.text.find("SHOULD_NOT_APPEAR") != std::string::npos; });
      check(lsp_hover.running() && hover_requests == 0 && !leaked_hover,
            "命令面板覆盖编辑区时鼠标悬停不请求也不绘制底层代码 LSP 提示");
      // 关掉命令面板，在首行行尾空白处（x=900 >> 代码宽度）停留同样不触发 hover；
      // 而真正悬停到第 2 行标识符（alpha_sym）上方时立刻正常触发。
      ui::KeyEvent esc;
      esc.key = ui::Key::Escape;
      ws_hov.key(esc);
      ws_hov.mouse_move(900, 96);
      std::this_thread::sleep_for(std::chrono::milliseconds(650));
      ws_hov.lsp_tick();
      lsp_hover.pump();
      check(hover_requests == 0, "鼠标停留在行尾空白区域不触发同一行末字符的 LSP 悬停提示");
      ws_hov.mouse_move(380, 118);  // 第 2 行 alpha_sym 上方
      std::this_thread::sleep_for(std::chrono::milliseconds(650));
      ws_hov.lsp_tick();
      lsp_hover.pump();
      check(hover_requests == 1, "鼠标真正停留在代码标识符上方时正常触发 LSP 悬停提示");
    }
    {
      // Sidebar 目录树 Git 状态向上聚合到祖先目录并绘制彩色小圆点。
      const fs::path sb_proj = h_temp.path / "sb_dir_git";
      fs::create_directories(sb_proj / "factors" / "core");
      write_file(sb_proj / "factors" / "core" / "alpha.py", "x = 1\n");
      fs::create_directories(sb_proj / "server" / "new_mod");
      write_file(sb_proj / "server" / "new_mod" / "a.py", "y = 2\n");
      ui::Sidebar sb;
      sb.set_metrics(8, 16, 20, 15);
      sb.resize({0, 0, 260, 500});
      sb.set_root(core::from_path(sb_proj));
      std::map<std::string, char> marks;
      marks[core::from_path(sb_proj / "factors" / "core" / "alpha.py")] = 'M';
      marks[core::from_path(sb_proj / "server" / "new_mod") + "/"] = 'U';
      sb.set_marks(std::move(marks));
      PositionPainter spp;
      sb.draw(spp, ui::resolve_theme("Quanta Light"), "", "");
      const auto dot_count = std::count_if(
          spp.entries.begin(), spp.entries.end(), [](const auto&) { return false; });
      (void)dot_count;
      // 使用 Mock/Cairo 或检查目录文字颜色：factors 应取修改色 0xB87514 而非普通灰色 text_secondary。
      struct ColorCapturePainter : PositionPainter {
        std::map<std::string, ui::Color> text_colors;
        std::vector<ui::Rect> dots;
        void text(double x, double y, std::string_view s, ui::Color c) override {
          PositionPainter::text(x, y, s, c);
          text_colors[std::string(s)] = c;
        }
        void fill_rounded(ui::Rect r, double rad, ui::Color c) override {
          PositionPainter::fill_rounded(r, rad, c);
          if (r.w == 6.0 && r.h == 6.0) dots.push_back(r);
        }
      } ccap;
      sb.draw(ccap, ui::resolve_theme("Quanta Light"), "", "");
      check(ccap.text_colors["factors"].r > 0.70 && ccap.text_colors["factors"].r < 0.74 &&
                !ccap.dots.empty(),
            "Sidebar 向祖先目录聚合 Git 修饰色并绘制目录圆点（含 ?? dir/）");
    }
    {
      // 远端 VFS 下也能安装 IPython 桥接启动脚本并建立可写的 IPYTHONDIR / MPLCONFIGDIR。
      struct MockRemoteBridgeVfs final : core::Vfs {
        std::map<std::string, std::string> files;
        std::vector<std::string> dirs;
        bool is_remote() const override { return true; }
        std::string target_label() const override { return "ssh://remote"; }
        core::FileStat stat(const std::string& p) override {
          core::FileStat st;
          st.exists = files.count(p) > 0;
          st.is_regular = st.exists;
          return st;
        }
        bool read_file(const std::string& p, std::string& out, std::string*) override {
          auto it = files.find(p);
          if (it == files.end()) return false;
          out = it->second;
          return true;
        }
        bool write_file_atomic(const std::string& p, std::string_view d, std::string*) override {
          files[p] = std::string(d);
          return true;
        }
        std::vector<core::DirEntry> list_dir(const std::string&) override { return {}; }
        bool mkdir_p(const std::string& p) override {
          dirs.push_back(p);
          return true;
        }
        bool remove_file(const std::string& p) override {
          files.erase(p);
          return true;
        }
        bool remove_tree(const std::string&) override { return true; }
        bool copy_tree(const std::string&, const std::string&) override { return true; }
        bool rename_path(const std::string&, const std::string&) override { return true; }
        std::string normalize_path(const std::string& p, const std::string&) override {
          return core::posix_normalize(p);
        }
        std::string parent_path(const std::string& p) override { return core::posix_parent(p); }
        std::string filename(const std::string& p) override { return core::posix_filename(p); }
        std::string join_path(const std::string& a, const std::string& b) override {
          return core::posix_join(a, b);
        }
        std::string relative_path(const std::string& f, const std::string& r) override {
          return core::posix_relative(f, r);
        }
        bool same_path(const std::string& a, const std::string& b) override { return a == b; }
        bool path_inside(const std::string& c, const std::string& r) override {
          return core::posix_path_inside(c, r);
        }
        std::string path_to_uri(const std::string& p) override { return core::posix_path_to_uri(p); }
        std::string uri_to_path(const std::string& u) override { return core::posix_uri_to_path(u); }
        std::string home_dir() override { return "/home/remote"; }
      } rvfs;
      std::string bdir, berr;
      const bool ok = core::install_ipython_bridge(
          "/home/remote/proj", "/home/remote/.cache/quanta/ipython", bdir, &berr, &rvfs);
      check(ok &&
                rvfs.files.count("/home/remote/.cache/quanta/ipython/profile_default/startup/"
                                 "00_quanta_bridge.py") == 1 &&
                std::find(rvfs.dirs.begin(), rvfs.dirs.end(),
                          "/home/remote/.cache/quanta/matplotlib") != rvfs.dirs.end(),
            "远端 SSH VFS 下同样创建 IPYTHONDIR/MPLCONFIGDIR 并写出 00_quanta_bridge.py");
    }
  }
  // 回归：慢速远端 SSH（每次 RPC 延迟 60ms）下，握手后预取挂载、惰性大文件占位、侧边栏展开/刷新、
  // FileDialog、打开远端文件与切换远端目录全部走后台线程池，UI 主线程 0 次 RPC 且单步 < 30 ms。
  {
    struct SlowRemoteVfs final : core::Vfs {
      explicit SlowRemoteVfs(std::thread::id ui) : ui_tid(ui) {}
      std::thread::id ui_tid;
      std::atomic<int> ui_rpcs{0};
      std::atomic<int> bg_rpcs{0};
      std::atomic<int> big1_reads{0};
      std::atomic<int> big2_reads{0};
      int delay_ms = 60;

      void record_rpc() {
        if (std::this_thread::get_id() == ui_tid)
          ++ui_rpcs;
        else
          ++bg_rpcs;
        std::this_thread::sleep_for(std::chrono::milliseconds(delay_ms));
      }

      bool is_remote() const override { return true; }
      std::string target_label() const override { return "ssh://slow@test"; }
      std::string home_dir() override { return "/home/u"; }
      std::string join_path(const std::string& a, const std::string& b) override {
        return core::posix_join(a, b);
      }
      std::string parent_path(const std::string& p) override { return core::posix_parent(p); }
      std::string filename(const std::string& p) override { return core::posix_filename(p); }
      std::string normalize_path(const std::string& p, const std::string& base = "") override {
        return core::posix_normalize(p, base);
      }
      std::string relative_path(const std::string& full, const std::string& root) override {
        return core::posix_relative(full, root);
      }
      bool same_path(const std::string& a, const std::string& b) override {
        return core::posix_normalize(a) == core::posix_normalize(b);
      }
      bool path_inside(const std::string& child, const std::string& root) override {
        return core::posix_path_inside(child, root);
      }
      std::string path_to_uri(const std::string& path) override {
        return core::posix_path_to_uri(path);
      }
      std::string uri_to_path(const std::string& uri) override {
        return core::posix_uri_to_path(uri);
      }
      core::FileStat stat(const std::string& path) override {
        record_rpc();
        core::FileStat s;
        if (path == "/home/u" || path == "/home/u/proj" || path == "/home/u/proj/sub" ||
            path == "/home/u/proj/lazy" || path == "/home/u/proj2") {
          s.exists = true;
          s.is_dir = true;
        } else if (path == "/home/u/proj/big1.log" || path == "/home/u/proj/big2.log") {
          s.exists = true;
          s.is_regular = true;
          s.size = 15LL * 1024 * 1024;
        } else if (path == "/home/u/proj/sub/main.cpp" || path == "/home/u/proj/doc.txt" ||
                   path == "/home/u/proj/lazy/inside.py" || path == "/home/u/proj2/app.cpp") {
          s.exists = true;
          s.is_regular = true;
          s.size = 32;
        }
        return s;
      }
      bool read_file(const std::string& path, std::string& out, std::string* = nullptr) override {
        record_rpc();
        if (path == "/home/u/proj/.quanta/settings.json") {
          out = R"({"expanded":["/home/u/proj/sub"]})";
          return true;
        }
        if (path == "/home/u/proj/sub/main.cpp") {
          out = "int main() { return 0; }\n";
          return true;
        }
        if (path == "/home/u/proj/doc.txt") {
          out = "remote_doc_ready\n";
          return true;
        }
        if (path == "/home/u/proj/big1.log") {
          ++big1_reads;
          out = "hydrated_big1_payload\n";
          return true;
        }
        if (path == "/home/u/proj/big2.log") {
          ++big2_reads;
          out = "hydrated_big2_payload\n";
          return true;
        }
        if (path == "/home/u/proj/lazy/inside.py") {
          out = "print('async_ok')\n";
          return true;
        }
        if (path == "/home/u/proj2/app.cpp") {
          out = "int app = 7;\n";
          return true;
        }
        return false;
      }
      bool write_file_atomic(const std::string&, std::string_view,
                             std::string* = nullptr) override {
        return false;
      }
      bool mkdir_p(const std::string&) override { return false; }
      bool remove_file(const std::string&) override { return false; }
      bool remove_tree(const std::string&) override { return false; }
      bool rename_path(const std::string&, const std::string&) override { return false; }
      bool copy_tree(const std::string&, const std::string&) override { return false; }
      std::vector<core::DirEntry> list_dir(const std::string& dir) override {
        record_rpc();
        if (dir == "/home/u/proj") {
          return {{"doc.txt", false}, {"lazy", true}, {"sub", true}};
        }
        if (dir == "/home/u/proj/sub") {
          return {{"main.cpp", false}};
        }
        if (dir == "/home/u/proj/lazy") {
          return {{"inside.py", false}};
        }
        if (dir == "/home/u/proj2") {
          return {{"app.cpp", false}};
        }
        return {};
      }
    };

    const std::thread::id ui_tid = std::this_thread::get_id();
    SlowRemoteVfs slow_vfs(ui_tid);
    ui::Workspace aws(ui::resolve_theme("Quanta Dark"));
    aws.set_persist_enabled(true);
    aws.set_vfs(&slow_vfs);
    aws.set_remote_status("slow@test", true, false);
    aws.set_async_remote_ui(true);
    aws.resize(1280, 860);
    aws.set_metrics(8, 16, 20, 15);

    const fs::path slow_state_dir = core::workspace_data_dir("ssh://slow@test:/home/u/proj");
    std::error_code slow_ec;
    fs::create_directories(slow_state_dir, slow_ec);
    const fs::path slow_state_file = slow_state_dir / "state.json";
    write_file(slow_state_file,
               R"({"expanded":["/home/u/proj/sub"],"active":0,)"
               R"("session":["/home/u/proj/sub/main.cpp",)"
               R"("/home/u/proj/big1.log","/home/u/proj/big2.log"]})");

    // 1) 后台预取文件夹 + 恢复会话：30MB 两个远端大文件仅建占位标签（0 字节预取）。
    std::vector<std::string> peek_exp, peek_sess;
    aws.peek_local_remote_state("ssh://slow@test", "/home/u/proj", peek_exp, peek_sess);
    ui::Workspace::RemoteFolderPrefetch pf;
    std::thread pre_t([&] {
      pf = ui::Workspace::prefetch_remote_folder(slow_vfs, "/home/u/proj", peek_exp, peek_sess);
    });
    pre_t.join();
    slow_vfs.ui_rpcs = 0;
    const auto t_mount0 = std::chrono::steady_clock::now();
    aws.apply_preloaded_remote_folder(std::move(pf));
    PositionPainter ap0;
    aws.draw(ap0);
    const double mount_ms =
        std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t_mount0)
            .count();
    std::printf("     SSH 预取挂载耗时=%.2f ms, ui_rpcs=%d, tabs=%d, big_reads=(%d,%d)\n",
                mount_ms, slow_vfs.ui_rpcs.load(), aws.tab_count(), slow_vfs.big1_reads.load(),
                slow_vfs.big2_reads.load());
    check(slow_vfs.ui_rpcs.load() == 0 && mount_ms < 50.0,
          "SSH 握手后预取挂载在 UI 线程 0 次 RPC 且不阻塞");
    check(aws.root_dir() == "/home/u/proj" && aws.tab_count() == 3 &&
              aws.active_tab_index() == 0 && painter_has_text(ap0, "main.cpp"),
          "预取挂载完整恢复侧边栏展开目录与会话标签且激活 main.cpp");
    check(slow_vfs.big1_reads.load() == 0 && slow_vfs.big2_reads.load() == 0,
          "连接远端工程时不提前下载后台 30MB 两个大文件标签");

    // 切到第 2 个标签 big1.log：只按需异步下载 big1.log，第 3 个标签 big2.log 仍 0 下载。
    double big1_x = 0, big1_y = 0;
    for (const auto& e : ap0.entries) {
      if (e.text.find("big1.log") != std::string::npos && e.baseline < 80) {
        big1_x = e.x + 10;
        big1_y = e.baseline - 4;
        break;
      }
    }
    check(big1_y > 0, "在标签栏定位惰性占位标签 big1.log");
    slow_vfs.ui_rpcs = 0;
    aws.mouse_down(big1_x, big1_y, false);
    check(slow_vfs.ui_rpcs.load() == 0, "点击切到占位大文件标签时不阻塞 UI 主线程");
    bool big1_hydrated = false;
    for (int i = 0; i < 120; ++i) {
      aws.poll_remote_async();
      PositionPainter ap_b1;
      aws.draw(ap_b1);
      if (painter_has_text(ap_b1, "hydrated_big1_payload")) {
        big1_hydrated = true;
        break;
      }
      std::this_thread::sleep_for(std::chrono::milliseconds(15));
    }
    check(big1_hydrated && slow_vfs.big1_reads.load() == 1 &&
              slow_vfs.big2_reads.load() == 0,
          "切到 big1.log 才异步下载该文件，未访问的 big2.log 仍保持 0 次下载");

    // 2) 点击未加载子目录 lazy，主线程立刻返回并显示 (加载中…)，后台完成后显示 inside.py。
    double lazy_x = 0, lazy_y = 0;
    for (const auto& e : ap0.entries) {
      if (e.text == "lazy" && e.x > 48 && e.x < 280) {
        lazy_x = e.x + 10;
        lazy_y = e.baseline - 4;
        break;
      }
    }
    check(lazy_y > 0, "在侧边栏定位未加载远端目录 lazy");
    slow_vfs.ui_rpcs = 0;
    const auto t_sb0 = std::chrono::steady_clock::now();
    aws.mouse_down(lazy_x, lazy_y, false);
    const double sb_click_ms =
        std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t_sb0)
            .count();
    PositionPainter ap_loading;
    aws.draw(ap_loading);
    check(slow_vfs.ui_rpcs.load() == 0 && sb_click_ms < 30.0 &&
              painter_has_text(ap_loading, "(加载中…)"),
          "点击未加载远端目录 0 次主线程 RPC 并立即展示 (加载中…)");

    bool saw_inside = false;
    for (int i = 0; i < 120; ++i) {
      aws.poll_remote_async();
      PositionPainter ap_check;
      aws.draw(ap_check);
      if (painter_has_text(ap_check, "inside.py")) {
        saw_inside = true;
        break;
      }
      std::this_thread::sleep_for(std::chrono::milliseconds(15));
    }
    check(saw_inside, "远端侧边栏目录展开在后台完成后异步显示 inside.py");

    // 异步刷新侧边栏也不应阻塞主线程。
    slow_vfs.ui_rpcs = 0;
    const auto t_ref0 = std::chrono::steady_clock::now();
    aws.refresh_remote_sidebar_async();
    const double ref_ms =
        std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t_ref0)
            .count();
    check(slow_vfs.ui_rpcs.load() == 0 && ref_ms < 20.0,
          "远端侧边栏 refresh_remote_sidebar_async 0 次主线程 RPC 且不阻塞");
    for (int i = 0; i < 100; ++i) {
      if (aws.poll_remote_async()) break;
      std::this_thread::sleep_for(std::chrono::milliseconds(15));
    }

    // 3) 异步打开远端文件 inside.py（0 次主线程 RPC，完成后自动切换标签）。
    slow_vfs.ui_rpcs = 0;
    const auto t_open0 = std::chrono::steady_clock::now();
    aws.open_or_focus_ui("/home/u/proj/lazy/inside.py", false);
    const double open_ms =
        std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t_open0)
            .count();
    PositionPainter ap_busy;
    aws.draw(ap_busy);
    check(slow_vfs.ui_rpcs.load() == 0 && open_ms < 20.0 &&
              painter_has_text(ap_busy, "正在打开 inside.py"),
          "open_or_focus_ui 打开远端文件 0 次主线程 RPC 且状态栏显示加载提示");
    bool opened_py = false;
    for (int i = 0; i < 120; ++i) {
      if (aws.poll_remote_async() && aws.tab_count() == 4) {
        opened_py = true;
        break;
      }
      std::this_thread::sleep_for(std::chrono::milliseconds(15));
    }
    check(opened_py, "open_or_focus_ui 后台读取完成后创建 inside.py 标签页");

    // 4) 远端 FileDialog 打开列目录 + 回车确认（均 0 次主线程 RPC）。
    slow_vfs.ui_rpcs = 0;
    const auto t_dlg0 = std::chrono::steady_clock::now();
    aws.open_remote_file_dialog(ui::FileMode::Open, "/home/u/proj", "");
    const double dlg_ms =
        std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t_dlg0)
            .count();
    PositionPainter ap_dlg0;
    aws.draw(ap_dlg0);
    check(slow_vfs.ui_rpcs.load() == 0 && dlg_ms < 20.0 &&
              painter_has_text(ap_dlg0, "加载中…"),
          "远端 FileDialog 打开瞬间 0 次主线程 RPC 并显示加载提示");
    bool dlg_loaded = false;
    for (int i = 0; i < 120; ++i) {
      aws.poll_remote_async();
      PositionPainter ap_dlg1;
      aws.draw(ap_dlg1);
      if (painter_has_text(ap_dlg1, "doc.txt")) {
        dlg_loaded = true;
        break;
      }
      std::this_thread::sleep_for(std::chrono::milliseconds(15));
    }
    check(dlg_loaded, "远端 FileDialog 后台列目录完成后渲染出 doc.txt");

    slow_vfs.ui_rpcs = 0;
    aws.text("doc.txt");
    ui::KeyEvent enter;
    enter.key = ui::Key::Enter;
    const auto t_ent0 = std::chrono::steady_clock::now();
    aws.key(enter);
    const double ent_ms =
        std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t_ent0)
            .count();
    check(slow_vfs.ui_rpcs.load() == 0 && ent_ms < 20.0,
          "远端 FileDialog 回车确认 0 次主线程 RPC 且不阻塞");
    bool dlg_confirmed = false;
    for (int i = 0; i < 150; ++i) {
      aws.poll_remote_async();
      if (aws.active_tab_index() == 4) {
        PositionPainter ap_doc;
        aws.draw(ap_doc);
        if (painter_has_text(ap_doc, "remote_doc_ready")) {
          dlg_confirmed = true;
          break;
        }
      }
      std::this_thread::sleep_for(std::chrono::milliseconds(15));
    }
    check(dlg_confirmed, "远端 FileDialog 异步确认并激活 doc.txt 标签页");

    // 5) open_folder_ui 异步切换远端目录（0 次主线程 RPC）。
    slow_vfs.ui_rpcs = 0;
    const auto t_fld0 = std::chrono::steady_clock::now();
    aws.open_folder_ui("/home/u/proj2");
    const double fld_ms =
        std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t_fld0)
            .count();
    check(slow_vfs.ui_rpcs.load() == 0 && fld_ms < 20.0,
          "open_folder_ui 切换远端目录 0 次主线程 RPC 且不阻塞");
    bool switched_dir = false;
    for (int i = 0; i < 150; ++i) {
      aws.poll_remote_async();
      if (aws.root_dir() == "/home/u/proj2") {
        switched_dir = true;
        break;
      }
      std::this_thread::sleep_for(std::chrono::milliseconds(15));
    }
    check(switched_dir, "open_folder_ui 后台预取完成后切换工作区到 /home/u/proj2");
    check(slow_vfs.ui_rpcs.load() == 0 && slow_vfs.bg_rpcs.load() > 0,
          "全链路远端 UI 操作累计主线程 RPC=0 且后台 RPC > 0");
    aws.set_persist_enabled(false);
    fs::remove_all(slow_state_dir, slow_ec);
    fs::remove_all(core::workspace_data_dir("ssh://slow@test:/home/u/proj2"), slow_ec);
  }
  // 回归：HostServices::shutdown() 重复调用且持有已 attach 的远端 transport 不触发悬垂崩溃。
  {
    platform::HostServices svc_sd;
    auto fake_py = std::make_unique<ScriptedTransport>();
    auto* raw_py = fake_py.get();
    svc_sd.lsp_py_remote_transport = std::move(fake_py);
    svc_sd.lsp_py.attach(raw_py);
    svc_sd.shutdown();
    svc_sd.shutdown();
    check(!svc_sd.lsp_py_remote_transport && svc_sd.shutdown_done,
          "HostServices::shutdown() 解绑远端 transport 且幂等安全（修复 macOS 退出 SIGSEGV）");
  }
  // 回归：多后端 Python LSP 选择、venv 探测与 active_python_venv_dir()。
  {
    const fs::path repo = temp.path / "py-multi-lsp";
    const fs::path py_file = repo / "app.py";
    write_file(py_file, "x = 1\n");
#ifdef _WIN32
    write_file(repo / "venv" / "Scripts" / "python.exe", "fake\n");
    write_file(repo / "venv" / "pyvenv.cfg", "home = C:\\Python\n");
#else
    write_file(repo / "venv" / "bin" / "python", "fake\n");
    write_file(repo / "venv" / "pyvenv.cfg", "home = /usr/bin\n");
#endif
    auto tr = std::make_unique<ScriptedTransport>();
    ScriptedTransport* scr = tr.get();
    core::LspClient py;
    py.attach(std::move(tr));
    ui::Workspace ws_py(ui::Theme{});
    ws_py.set_metrics(8, 16, 20, 15);
    ws_py.resize(1280, 860);
    ws_py.tool_checker = [](const std::string& probe) {
      return probe == "basedpyright-langserver" || probe == "ty" || probe == "ruff";
    };
    ws_py.set_lsp_servers(nullptr, &py);
    ws_py.open_folder(repo.string());
    ws_py.open_path(py_file.string());
    ws_py.lsp_tick();
    check(scr->starts == 1 && scr->command == "basedpyright-langserver --stdio",
          "Python LSP auto 模式优先启动 basedpyright-langserver --stdio");
    check(ws_py.active_python_venv_dir().find("venv") != std::string::npos,
          "工作区自动识别非点号 venv 目录并提供 active_python_venv_dir()");

    // 切换为 ty 后立即重启并采用 ty server。
    write_file(repo / ".quanta" / "settings.json", R"({"python_lsp":"ty"})");
    ws_py.open_folder(repo.string());
    ws_py.open_path(py_file.string());
    ws_py.restart_python_lsp();
    ws_py.lsp_tick();
    check(scr->command == "ty server",
          "Python LSP 切换为 ty 后启动 ty server");

    // 切换为 ruff 后立即重启并采用 ruff server。
    write_file(repo / ".quanta" / "settings.json", R"({"python_lsp":"ruff"})");
    ws_py.open_folder(repo.string());
    ws_py.open_path(py_file.string());
    ws_py.restart_python_lsp();
    ws_py.lsp_tick();
    check(scr->command == "ruff server",
          "Python LSP 切换为 ruff 后启动 ruff server");
  }
  // 回归：SSH + ty 连续打字时，按键路径 0 次同步远端 VFS RPC、合并防抖为单次增量 didChange + completion，
  // 且 ty 运行时不额外拉起 Jedi 辅助进程。
  {
    struct CountingRemoteVfs final : core::Vfs {
      std::atomic<int> rpcs{0};
      std::string content;
      bool is_remote() const override { return true; }
      std::string target_label() const override { return "ssh://ty-test"; }
      std::string home_dir() override { return "/home/u"; }
      std::string normalize_path(const std::string& p, const std::string& base = "") override {
        return core::posix_normalize(p, base);
      }
      std::string parent_path(const std::string& p) override { return core::posix_parent(p); }
      std::string filename(const std::string& p) override { return core::posix_filename(p); }
      std::string join_path(const std::string& a, const std::string& b) override {
        return core::posix_join(a, b);
      }
      std::string relative_path(const std::string& full, const std::string& root) override {
        return core::posix_relative(full, root);
      }
      bool same_path(const std::string& a, const std::string& b) override {
        return core::posix_normalize(a) == core::posix_normalize(b);
      }
      bool path_inside(const std::string& child, const std::string& root) override {
        return core::posix_path_inside(child, root);
      }
      std::string path_to_uri(const std::string& p) override { return core::posix_path_to_uri(p); }
      std::string uri_to_path(const std::string& u) override { return core::posix_uri_to_path(u); }
      core::FileStat stat(const std::string& p) override {
        ++rpcs;
        core::FileStat st;
        if (p == "/home/u/proj") {
          st.exists = true;
          st.is_dir = true;
        } else if (p == "/home/u/proj/app.py") {
          st.exists = true;
          st.is_regular = true;
          st.size = content.size();
        }
        return st;
      }
      bool read_file(const std::string& p, std::string& out, std::string* = nullptr) override {
        ++rpcs;
        if (p == "/home/u/proj/app.py") {
          out = content;
          return true;
        }
        return false;
      }
      bool write_file_atomic(const std::string&, std::string_view,
                             std::string* = nullptr) override {
        return true;
      }
      bool mkdir_p(const std::string&) override { return true; }
      bool remove_file(const std::string&) override { return true; }
      bool remove_tree(const std::string&) override { return true; }
      bool copy_tree(const std::string&, const std::string&) override { return true; }
      bool rename_path(const std::string&, const std::string&) override { return true; }
      std::vector<core::DirEntry> list_dir(const std::string&) override { return {}; }
    };
    CountingRemoteVfs rvfs;
    rvfs.content = "import os\n" + std::string(30000, '#') + "\nx = 1\n";

    ScriptedTransport lsp_tr;
    core::LspClient py_lsp;
    py_lsp.attach(&lsp_tr);

    struct CountingJediTransport final : core::LspTransport {
      int starts = 0;
      bool start(const std::string&, const std::string&) override {
        ++starts;
        return false;
      }
      void write(std::string_view) override {}
      std::string read_available() override { return {}; }
      int fd() const override { return -1; }
      bool alive() const override { return false; }
      void stop() override {}
    };
    CountingJediTransport jedi_tr;
    core::PythonCompleter jedi;
    jedi.attach(&jedi_tr);
    jedi.set_remote_mode(true);

    ui::Workspace ws(ui::Theme{});
    ws.set_persist_enabled(false);
    ws.set_vfs(&rvfs);
    ws.set_python_completer(&jedi);
    ws.set_lsp_servers(nullptr, &py_lsp);
    ws.tool_probe = [](const std::string& cmd, core::ToolProbeMode) { return cmd == "ty"; };
    ws.resize(1100, 700);
    ws.open_folder("/home/u/proj");
    ws.open_path("/home/u/proj/app.py");
    ws.lsp_tick();
    const std::string init_resp =
        R"({"jsonrpc":"2.0","id":1,"result":{"capabilities":{"textDocumentSync":{"change":2,"openClose":true}}}})";
    lsp_tr.incoming +=
        "Content-Length: " + std::to_string(init_resp.size()) + "\r\n\r\n" + init_resp;
    py_lsp.pump();
    ws.lsp_tick();

    // 连续输入 16 个标识符字符：期间 0 次同步 VFS RPC、0 次 Jedi 拉起、0 次同步 didChange/completion。
    rvfs.rpcs = 0;
    lsp_tr.outgoing.clear();
    const std::string typed = "factor_signal_ab";
    for (char ch : typed) ws.text(std::string_view(&ch, 1));
    check(rvfs.rpcs.load() == 0, "SSH + ty 连续打字按键热路径 0 次同步 VFS stat/read_file RPC");
    check(jedi_tr.starts == 0, "SSH + ty 运行时按键不再拉起竞争的 Jedi 辅助进程");
    check(lsp_tr.outgoing.empty(), "SSH + ty 连续输入标识符期间防抖合并，不逐字发送 didChange/补全");

    // 停顿超过 140ms 后只发送 1 次极小增量 didChange + 1 次 completion。
    std::this_thread::sleep_for(std::chrono::milliseconds(160));
    ws.lsp_tick();
    size_t did_changes = 0;
    for (size_t at = 0; (at = lsp_tr.outgoing.find("textDocument/didChange", at)) != std::string::npos;
         at += 22)
      ++did_changes;
    size_t comp_reqs = 0;
    for (size_t at = 0; (at = lsp_tr.outgoing.find("textDocument/completion", at)) != std::string::npos;
         at += 23)
      ++comp_reqs;
    check(did_changes == 1 && comp_reqs == 1 && lsp_tr.outgoing.size() < 1200 &&
              rvfs.rpcs.load() == 0 && jedi_tr.starts == 0,
          "SSH + ty 输入停顿后合并为 1 次增量 didChange (<1.2KB) + 1 次补全，且全程 0 次 VFS RPC");
  }
  // 回归：未挂载 Python LSP（仅 Jedi 辅助进程）时，连续 lsp_tick 周期性 close_lsp_document
  // 不得抹掉 45ms 防抖补全计时器，到点后仍能触发 Jedi 补全请求。
  {
    const fs::path repo = temp.path / "py-jedi-debounce";
    const fs::path py_file = repo / "main.py";
    write_file(py_file, "value = [1, 2, 3]\nvalue.");
    ScriptedTransport jedi_tr;
    core::PythonCompleter jedi;
    jedi.attach(&jedi_tr);
    ui::Workspace ws_j(ui::Theme{});
    ws_j.set_persist_enabled(false);
    ws_j.set_metrics(8, 16, 20, 15);
    ws_j.resize(1100, 700);
    ws_j.set_python_completer(&jedi);
    ws_j.open_folder(repo.string());
    ws_j.open_path(py_file.string());
    ui::KeyEvent end_key;
    end_key.key = ui::Key::End;
    end_key.ctrl = true;
    ws_j.key(end_key);
    ws_j.text("ap");
    // 防抖到期前多次 lsp_tick() 不能清掉待触发的补全计时器。
    ws_j.lsp_tick();
    ws_j.lsp_tick();
    std::this_thread::sleep_for(std::chrono::milliseconds(60));
    ws_j.lsp_tick();
    check(jedi_tr.starts == 1 && jedi_tr.outgoing.find("value.ap") != std::string::npos,
          "无 LSP 时防抖到期前多次 lsp_tick 不抹掉补全计时器，到点正常触发 Jedi 补全");
  }
      // 回归：SmoothScroller 临界阻尼弹簧跨多帧平滑收敛（供编辑器与 PDF 预览共用）。
      ui::SmoothScroller sc(30.0);
      sc.jump_to(0.0);
      sc.set_target(10.0, 0.005, 0.05);
      check(sc.animating(), "SmoothScroller 设置新目标后进入动画态");
      sc.set_dt_ms(16.0);
      const double p1 = sc.step();
      check(p1 > 0.0 && p1 < 10.0, "SmoothScroller 首帧产生中间插值位置");
      double last = p1;
      for (int i = 0; i < 60 && sc.animating(); ++i) {
        sc.set_dt_ms(16.0);
        last = sc.step();
      }
      check(!sc.animating() && std::abs(last - 10.0) < 1e-6,
            "SmoothScroller 在多帧 VSync dt 后平滑收敛到目标位置");

      // 回归：统一 ScrollModel 区分整数离散滚轮（平滑）与小数连续触控板（1:1 瞬时）。
      ui::ScrollModel sm;
      sm.wheel_by(3.0, 100, 10.0);
      check(sm.animating() && sm.pos == 3.0 && sm.draw_pos() == 0.0,
            "ScrollModel 整数滚轮进入弹簧动画并立即更新目标 pos");
      sm.set_dt_ms(16.0);
      const double mid_pos = sm.step_frame();
      check(mid_pos > 0.0 && mid_pos < 3.0, "ScrollModel 离散滚轮首帧产生中间插值");
      sm.wheel_by(0.4, 100, 10.0);
      check(!sm.animating() && std::abs(sm.pos - (mid_pos + 0.4)) < 1e-9,
            "ScrollModel 连续触控板增量停止弹簧并 1:1 跟手推进");
      sm.wheel_by(3.0, 100, 10.0);
      sm.scroll_to(20.0, 100, 10.0);
      check(!sm.animating() && sm.pos == 20.0 && sm.draw_pos() == 20.0,
            "ScrollModel scroll_to 立即同步弹簧，避免拖拽滚动条时回弹");

      // 回归：不同行高视图（Editor=28 / Sidebar=38 / Search=58 / PDF=px）滚 1 格移动相同物理像素。
      ui::ScrollModel sm_ed, sm_sb, sm_sr, sm_px;
      constexpr double kBaseLh = 28.0;
      sm_ed.wheel_by_rows(3.0, kBaseLh, 28.0, 200, 20.0);
      sm_sb.wheel_by_rows(3.0, kBaseLh, 38.0, 200, 20.0);
      sm_sr.wheel_by_rows(3.0, kBaseLh, 58.0, 200, 20.0);
      sm_px.wheel_by_px(3.0, kBaseLh, 5000.0);
      const double px_ed = sm_ed.pos * 28.0;
      const double px_sb = sm_sb.pos * 38.0;
      const double px_sr = sm_sr.pos * 58.0;
      const double px_px = sm_px.pos;
      check(std::abs(px_ed - 84.0) < 1e-9 && std::abs(px_sb - 84.0) < 1e-9 &&
                std::abs(px_sr - 84.0) < 1e-9 && std::abs(px_px - 84.0) < 1e-9,
            "Editor/Sidebar/Search/PDF 滚轮 1 格移动完全一致的物理像素（84px）");

      // 回归：draw_frac_y 必须对齐到 dpr 物理像素格，消除非整数缩放下的字形亚像素抖动。
      ui::ScrollModel sm_dpr;
      sm_dpr.scroll_to(1.13, 100, 10.0);
      const double fy_15 = sm_dpr.draw_frac_y(28.0, 1.5);
      check(std::abs(fy_15 * 1.5 - std::round(fy_15 * 1.5)) < 1e-9,
            "ScrollModel draw_frac_y 在 1.5x 缩放下严格对齐物理像素格");

      // 回归：EditorView 触控板小数滚动后再触发离散滚轮，目标值严格保持 +3.0 浮点连续。
      core::Document ed_doc;
      std::string ed_txt;
      for (int i = 0; i < 80; ++i) ed_txt += "line\n";
      ed_doc.insert(0, ed_txt);
      ui::EditorView ed_view(ed_doc, ui::resolve_theme("Quanta Light"));
      ed_view.set_metrics(8, 16, 20, 15);
      ed_view.resize(800, 400);
      ed_view.scroll_precise(0.4);
      ed_view.scroll_rows(3);
      check(std::abs(ed_view.visual_scroll_pos() - 0.4) < 1e-9 && ed_view.animating(),
            "EditorView 小数滚动后接离散滚轮从当前浮点显示位置平滑起步");
      for (int i = 0; i < 80 && ed_view.animating(); ++i) {
        ed_view.set_anim_dt_ms(16.0);
        PositionPainter ep;
        ed_view.draw(ep, false);
      }
      check(std::abs(ed_view.visual_scroll_pos() - 3.4) < 1e-3,
            "EditorView 小数 0.4 后接离散 +3 严格收敛到 3.4 而非截断到 3.0");
    }
    {
      // 远端 VFS 下也能安装 IPython 桥接启动脚本并建立可写的 IPYTHONDIR / MPLCONFIGDIR。
      struct MockRemoteBridgeVfs final : core::Vfs {
        std::map<std::string, std::string> files;
        std::vector<std::string> dirs;
        bool is_remote() const override { return true; }
        std::string target_label() const override { return "ssh://remote"; }
        core::FileStat stat(const std::string& p) override {
          core::FileStat st;
          st.exists = files.count(p) > 0;
          st.is_regular = st.exists;
          return st;
        }
        bool read_file(const std::string& p, std::string& out, std::string*) override {
          auto it = files.find(p);
          if (it == files.end()) return false;
          out = it->second;
          return true;
        }
        bool write_file_atomic(const std::string& p, std::string_view d, std::string*) override {
          files[p] = std::string(d);
          return true;
        }
        std::vector<core::DirEntry> list_dir(const std::string&) override { return {}; }
        bool mkdir_p(const std::string& p) override {
          dirs.push_back(p);
          return true;
        }
        bool remove_file(const std::string& p) override {
          files.erase(p);
          return true;
        }
        bool remove_tree(const std::string&) override { return true; }
        bool copy_tree(const std::string&, const std::string&) override { return true; }
        bool rename_path(const std::string&, const std::string&) override { return true; }
        std::string normalize_path(const std::string& p, const std::string&) override {
          return core::posix_normalize(p);
        }
        std::string parent_path(const std::string& p) override { return core::posix_parent(p); }
        std::string filename(const std::string& p) override { return core::posix_filename(p); }
        std::string join_path(const std::string& a, const std::string& b) override {
          return core::posix_join(a, b);
        }
        std::string relative_path(const std::string& f, const std::string& r) override {
          return core::posix_relative(f, r);
        }
        bool same_path(const std::string& a, const std::string& b) override { return a == b; }
        bool path_inside(const std::string& c, const std::string& r) override {
          return core::posix_path_inside(c, r);
        }
        std::string path_to_uri(const std::string& p) override { return core::posix_path_to_uri(p); }
        std::string uri_to_path(const std::string& u) override { return core::posix_uri_to_path(u); }
        std::string home_dir() override { return "/home/remote"; }
      } rvfs;
      std::string bdir, berr;
      const bool ok = core::install_ipython_bridge(
          "/home/remote/proj", "/home/remote/.cache/quanta/ipython", bdir, &berr, &rvfs);
      check(ok &&
                rvfs.files.count("/home/remote/.cache/quanta/ipython/profile_default/startup/"
                                 "00_quanta_bridge.py") == 1 &&
                std::find(rvfs.dirs.begin(), rvfs.dirs.end(),
                          "/home/remote/.cache/quanta/matplotlib") != rvfs.dirs.end(),
            "远端 SSH VFS 下同样创建 IPYTHONDIR/MPLCONFIGDIR 并写出 00_quanta_bridge.py");
    }
    {
      // 回归：CairoPainter::scroll_copy 整行块搬运（全宽单次 memmove/memcpy）与像素参考完全等价。
      constexpr int kW = 120, kH = 90;
      auto make_grad = []() {
        cairo_surface_t* s = cairo_image_surface_create(CAIRO_FORMAT_RGB24, kW, kH);
        cairo_surface_flush(s);
        unsigned char* d = cairo_image_surface_get_data(s);
        const int st = cairo_image_surface_get_stride(s);
        for (int y = 0; y < kH; ++y) {
          for (int x = 0; x < kW; ++x) {
            d[y * st + x * 4 + 0] = static_cast<unsigned char>((x * 3 + y * 5) & 0xFF);
            d[y * st + x * 4 + 1] = static_cast<unsigned char>((y * 7) & 0xFF);
            d[y * st + x * 4 + 2] = static_cast<unsigned char>((x * 11) & 0xFF);
            d[y * st + x * 4 + 3] = 0xFF;
          }
        }
        cairo_surface_mark_dirty(s);
        return s;
      };
      auto cmp_surf = [&](cairo_surface_t* a, cairo_surface_t* b, int y0, int y1) {
        cairo_surface_flush(a);
        cairo_surface_flush(b);
        const unsigned char* pa = cairo_image_surface_get_data(a);
        const unsigned char* pb = cairo_image_surface_get_data(b);
        const int sa = cairo_image_surface_get_stride(a);
        const int sb = cairo_image_surface_get_stride(b);
        for (int y = y0; y < y1; ++y) {
          if (std::memcmp(pa + y * sa, pb + y * sb, kW * 4) != 0) return false;
        }
        return true;
      };
      cairo_surface_t* src = make_grad();
      cairo_surface_t* dst_ext = make_grad();
      cairo_surface_t* dst_inp = make_grad();
      cairo_t* cr_ext = cairo_create(dst_ext);
      cairo_t* cr_inp = cairo_create(dst_inp);
      ui::CairoPainter p_ext(cr_ext, kW, kH, 14.0);
      ui::CairoPainter p_inp(cr_inp, kW, kH, 14.0);
      p_ext.set_scroll_source(src);
      check(p_ext.scroll_copy(ui::Rect{0, 10, kW, 70}, -12.0) &&
                p_inp.scroll_copy(ui::Rect{0, 10, kW, 70}, -12.0),
            "CairoPainter 全宽整行 scroll_copy 向上平移成功");
      check(cmp_surf(dst_ext, dst_inp, 10, 80 - 12),
            "CairoPainter 全宽 scroll_copy 跨缓冲 memcpy 与原地 memmove 向上搬运逐像素一致");
      check(cmp_surf(dst_ext, src, 0, 10) && cmp_surf(dst_ext, src, 80, kH),
            "CairoPainter 全宽 scroll_copy 不越界改写区域外像素");
      cairo_destroy(cr_ext);
      cairo_destroy(cr_inp);
      cairo_surface_destroy(dst_ext);
      cairo_surface_destroy(dst_inp);
      dst_ext = make_grad();
      dst_inp = make_grad();
      cr_ext = cairo_create(dst_ext);
      cr_inp = cairo_create(dst_inp);
      ui::CairoPainter p_ext2(cr_ext, kW, kH, 14.0);
      ui::CairoPainter p_inp2(cr_inp, kW, kH, 14.0);
      p_ext2.set_scroll_source(src);
      check(p_ext2.scroll_copy(ui::Rect{0, 10, kW, 70}, 15.0) &&
                p_inp2.scroll_copy(ui::Rect{0, 10, kW, 70}, 15.0),
            "CairoPainter 全宽整行 scroll_copy 向下平移成功");
      check(cmp_surf(dst_ext, dst_inp, 25, 80),
            "CairoPainter 全宽 scroll_copy 跨缓冲 memcpy 与原地 memmove 向下搬运逐像素一致");
      cairo_destroy(cr_ext);
      cairo_destroy(cr_inp);
      cairo_surface_destroy(dst_ext);
      cairo_surface_destroy(dst_inp);
      cairo_surface_destroy(src);
    }
    {
      // 回归：pump_workspace_runtime 后台刷新在 Git/磁盘状态未变时不得破坏 scroll_blit。
      const fs::path sb_dir = temp.path / "scroll_pump_guard";
      fs::create_directories(sb_dir);
      const fs::path sb_file = sb_dir / "sample.cpp";
      std::string src;
      for (int i = 0; i < 120; ++i) {
        src += "int line_" + std::to_string(i) + " = " + std::to_string(i) + ";\n";
      }
      write_file(sb_file, src);

      ui::Workspace ws_p(ui::resolve_theme("Quanta Light"));
      platform::HostServices svc_p;
      platform::bind_workspace_host(ws_p, svc_p, "test", "gdb -q --interpreter=dap", true);
      ws_p.set_lsp_servers(nullptr, nullptr);
      ws_p.set_git_runner([](const std::string& cmd) -> std::string {
        if (cmd.find("status") != std::string::npos) return "## main\n M sample.cpp\n";
        if (cmd.find("diff") != std::string::npos) return "@@ -1 +1 @@\n";
        return "";
      });
      ws_p.open_folder(sb_dir.string());
      ws_p.open_path(sb_file.string());

      cairo_surface_t* surf = cairo_image_surface_create(CAIRO_FORMAT_RGB24, 1000, 700);
      cairo_t* cr = cairo_create(surf);
      ui::CairoPainter painter(cr, 1000, 700, 15.0);
      ws_p.set_metrics(painter.advance(), painter.advance_wide(), painter.line_height(),
                       painter.ascent());
      ws_p.resize(1000, 700);
      ui::FrameUpdate upd;
      ws_p.draw_retained(painter, upd);
      for (int k = 0; k < 10; ++k) {
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
        platform::pump_workspace_runtime(ws_p, svc_p);
        ws_p.draw_retained(painter, upd);
      }

      ws_p.scroll_at(600, 350, 3.0, false, false);
      ws_p.force_disk_refresh();
      platform::pump_workspace_runtime(ws_p, svc_p);
      std::this_thread::sleep_for(std::chrono::milliseconds(15));
      platform::pump_workspace_runtime(ws_p, svc_p);
      check(!ws_p.needs_full_repaint(),
            "后台 disk/scm/git 刷新在状态未变时不触发 full_repaint_");
      const bool drew = ws_p.draw_retained(painter, upd);
      check(drew && upd.has_scroll,
            "后台刷新状态下编辑器滚动仍保持 scroll_blit 局部平移");

      cairo_destroy(cr);
      cairo_surface_destroy(surf);
      svc_p.shutdown();
  // 回归：点击全局底栏（空白区或 × 错误徽标）严禁穿透到编辑区引起滚动下移与选行。
  {
    const fs::path sb_file = temp.path / "status_bar_click.py";
    std::string body;
    for (int i = 0; i < 80; ++i) body += "x_" + std::to_string(i) + " = " + std::to_string(i) + "\n";
    write_file(sb_file, body);
    auto wrap_lsp = [](const std::string& json) {
      return "Content-Length: " + std::to_string(json.size()) + "\r\n\r\n" + json;
    };
    ui::Workspace ws_sb(ui::Theme{});
    ws_sb.set_metrics(8, 16, 20, 15);
    ws_sb.resize(1200, 600);
    auto diag_tr = std::make_unique<ScriptedTransport>();
    ScriptedTransport* diag_scr = diag_tr.get();
    core::LspClient diag_py;
    diag_py.attach(std::move(diag_tr));
    ws_sb.set_lsp_servers(nullptr, &diag_py);
    ws_sb.open_path(sb_file.string());
    ws_sb.lsp_tick();
    const std::string uri =
        core::path_to_uri(core::from_path(fs::absolute(sb_file).lexically_normal()));
    diag_scr->incoming += wrap_lsp(R"({"jsonrpc":"2.0","id":1,"result":{"capabilities":{}}})");
    diag_py.pump();
    ws_sb.lsp_tick();
    diag_scr->incoming += wrap_lsp(
        std::string(R"({"jsonrpc":"2.0","method":"textDocument/publishDiagnostics",)") +
        R"("params":{"uri":")" + uri +
        R"(","diagnostics":[{"range":{"start":{"line":0,"character":0},)" +
        R"("end":{"line":0,"character":3}},"severity":1,"message":"测试诊断错误"}]}})");
    diag_py.pump();
    ws_sb.lsp_tick();

    PositionPainter pp_before;
    ws_sb.draw(pp_before);
    const int before_row = ws_sb.active_scroll_row();
    const double before_pos = ws_sb.active_scroll_pos();
    // 1) 点状态栏空白处：零滚动、不穿透到编辑区。
    ws_sb.mouse_down(500, 588, false);
    ws_sb.mouse_move(540, 592);
    ws_sb.mouse_up(540, 592);
    PositionPainter pp_blank;
    ws_sb.draw(pp_blank);
    check(ws_sb.active_scroll_row() == before_row && ws_sb.active_scroll_pos() == before_pos,
          "点击状态栏空白处不穿透到编辑区改变滚动位置");
    const bool ln_unchanged = std::any_of(
        pp_blank.texts.begin(), pp_blank.texts.end(),
        [](const std::string& tx) { return tx.find("Ln 1, Col 1") != std::string::npos; });
    check(ln_unchanged, "点击状态栏空白处不穿透到编辑区移动光标或产生选区");

    // 2) 点 × 1 诊断徽标：零滚动、不穿透，并且打开问题面板显示具体错误。
    double dx = 0, dy = 0;
    for (const auto& e : pp_blank.entries) {
      if (e.text == "× 1") {
        dx = e.x + 6;
        dy = e.baseline - 4;
        break;
      }
    }
    check(dx > 0 && dy > 0, "状态栏正确渲染出 × 1 错误徽标");
    ws_sb.mouse_down(dx, dy, false);
    ws_sb.mouse_up(dx, dy);
    check(ws_sb.active_scroll_row() == before_row && ws_sb.active_scroll_pos() == before_pos,
          "点击状态栏 × 1 诊断徽标不穿透到编辑区改变滚动位置");
    PositionPainter pp_after;
    ws_sb.draw(pp_after);
    const bool saw_problem = std::any_of(
        pp_after.texts.begin(), pp_after.texts.end(),
        [](const std::string& tx) { return tx.find("测试诊断错误") != std::string::npos; });
    check(saw_problem, "点击状态栏 × 1 打开问题面板并显示具体错误");
  }
  // 回归：UiFontScope 下先调用 text_width() 再绘制 Box Drawing 制表符（ty/basedpyright 树形报错），
  // 必须通过 glyph_info 回退链与 GlyphSink 切换 scaled_font 真正画出字形，绝不出现空白或 [NO GLYPH]。
  {
    cairo_surface_t* surf = cairo_image_surface_create(CAIRO_FORMAT_RGB24, 160, 48);
    cairo_t* cr = cairo_create(surf);
    ui::CairoPainter cp(cr, 160, 48, 15.0);
    cp.fill({0, 0, 160, 48}, ui::Color::hex(0xFFFFFF));
    {
      ui::UiFontScope sc(cp);
      const double w = cp.text_width("├──");
      check(w > 10.0, "UiFontScope 下制表符 text_width 返回有效正宽度");
      cp.text(10, 30, "├──", ui::Color::hex(0x000000));
    }
    cairo_surface_flush(surf);
    const unsigned char* data = cairo_image_surface_get_data(surf);
    const int stride = cairo_image_surface_get_stride(surf);
    int ink = 0;
    for (int y = 0; y < 48; ++y) {
      for (int x = 0; x < 100; ++x) {
        const unsigned char* px = data + y * stride + x * 4;
        if (px[0] < 200 || px[1] < 200 || px[2] < 200) ++ink;
      }
    }
    check(ink > 15, "UiFontScope 先测宽后绘制 Box Drawing 制表符真实出墨无空白/豆腐块");
    cairo_destroy(cr);
    cairo_surface_destroy(surf);
  }
  }
  std::printf("\n%s (%d failed)\n", g_failed == 0 ? "ALL PASS" : "FAILURES", g_failed);
  const int rc = g_failed == 0 ? 0 : 1;
  {
    std::error_code ec;
    fs::remove_all(temp.path, ec);
  }
  platform::finalize_pdf_process_exit(rc);
  return rc;
}
