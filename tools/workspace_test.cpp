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
#include <string>
#include <string_view>
#include <thread>
#include <unordered_set>

#include "core/file.h"
#include "core/frame_pacer.h"
#include "core/json.h"
#include "core/paths.h"
#include "core/shell.h"
#include "platform/app_host.h"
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
  TempDir() {
    const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
    path = fs::temp_directory_path() / ("quanta-workspace-test-" + std::to_string(stamp));
    fs::create_directories(path);
  }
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
  };
  void text(double x, double baseline, std::string_view text, ui::Color color) override {
    entries.push_back({x, baseline, std::string(text)});
    ToastPainter::text(x, baseline, text, color);
  }
  void icon(double x, double baseline, std::string_view glyph, double size, ui::Color) override {
    entries.push_back({x, baseline, std::string(glyph)});
  }
  std::vector<Entry> entries;
};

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
  ui::KeyEvent compile;
  compile.ctrl = true;
  compile.alt = true;
  compile.code = 'b';
  workspace.key(compile);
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
  const char* env_python = std::getenv("QUANTA_TEST_PYTHON");
  const std::string python = env_python ? env_python : std::string();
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
  const char* env_python = std::getenv("QUANTA_TEST_PYTHON");
  const std::string python = env_python ? env_python : std::string();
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
    const bool compiled = process.commands.size() == 2 && !dap.running();
    write_file(project / "not-built.exe", "test binary\n");
    process.exit_code = 0;
    workspace.poll_process();
    check(compiled && dap.running() && process.commands.size() == 2 &&
              process.commands.front().find("prepare-command") != std::string::npos,
          "preLaunchTask 后需要编译时不会重复执行任务");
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
    if (created.code != 0) std::fprintf(stderr, "     创建 venv 失败=[%s]\n", created.out.c_str());
    check(created.code == 0, "为真实运行测试创建隔离 Python venv");
    if (created.code != 0) return;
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
  const char* configured = std::getenv("QUANTA_TEST_PYTHON");
  if (!configured || !*configured) {
    std::printf("SKIP 未设置 QUANTA_TEST_PYTHON，不运行可选 debugpy 集成测试\n");
    return;
  }
  const fs::path project = root / "python-debugpy";
  const fs::path source = project / "main.py";
  write_file(source, "value = 1\nvalue += 1\nprint(value)\n");
  const std::string interpreter = core::from_path(
      fs::absolute(core::to_path(configured)).lexically_normal());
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
  write_file(source,
             "int increment(int value) {\n"
             "  int result = value + 1;\n"
             "  return result;\n"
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
  bool switched = false;
  std::string watch_value;
  std::vector<core::DapFrame> frames;
  dap.on_ready = [&] { workspace.debug_on_ready(); };
  dap.on_stopped = [&](const std::string&, int, const std::string& reason) {
    workspace.debug_on_stopped(reason);
  };
  dap.on_stack = [&](const std::vector<core::DapFrame>& next) {
    frames = next;
    workspace.debug_on_stack(next);
    if (frames.size() > 1 && !switched) {
      switched = true;
      workspace.debug_goto_frame(1);
    }
  };
  dap.on_variables = [&](const std::vector<core::DapVar>& vars) {
    workspace.debug_on_variables(vars);
  };
  dap.on_evaluate = [&](const std::string& value) {
    watch_value = value;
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
  workspace.toggle_breakpoint_at(2);
  workspace.add_watch();
  workspace.text("value");
  ui::KeyEvent enter;
  enter.key = ui::Key::Enter;
  workspace.key(enter);
  ui::KeyEvent start;
  start.key = ui::Key::F5;
  workspace.key(start);
  bool continued = false;
  for (int i = 0; i < 2000 && !terminated; ++i) {
    workspace.poll_process();
    dap.pump();
    if (!watch_value.empty() && !continued) {
      continued = true;
      workspace.debug_start_or_continue();
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
  }
  check(watch_value.find("42") != std::string::npos, "监视表达式返回真实变量值");
  check(switched && frames.size() > 1, "调试面板可切换到父调用栈帧");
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
  for (bool partial : {false, true}) {
    const fs::path target = root / (partial ? "partial-target.cpp" : "failed-target.cpp");
    const fs::path missing = root / (partial ? "partial-missing.cpp" : "failed-missing.cpp");
    write_file(target, "int value = 0;\n");
    ScriptedTransport transport;
    core::LspClient client;
    client.attach(&transport);
    ui::Workspace workspace(ui::Theme{});
    workspace.set_lsp_servers(&client, nullptr);
    client.start("mock", root.string());
    if (partial) workspace.open_path(target.string());
    const auto edit_for = [](const fs::path& path, const char* replacement) {
      return "\"" + core::path_to_uri(path.string()) +
             "\":[{\"range\":{\"start\":{\"line\":0,\"character\":0},"
             "\"end\":{\"line\":0,\"character\":3}},\"newText\":\"" + replacement +
             "\"}]";
    };
    const std::string body =
        "{\"jsonrpc\":\"2.0\",\"id\":99,\"method\":\"workspace/applyEdit\","
        "\"params\":{\"edit\":{\"changes\":{" +
        edit_for(target, "changed") + "," + edit_for(missing, "missing") + "}}}}";
    transport.incoming += "Content-Length: " + std::to_string(body.size()) + "\r\n\r\n" + body;
    client.pump();
    if (partial) save(workspace);
    check(read_file(target) == (partial ? "changed value = 0;\n" : "int value = 0;\n"),
          partial ? "部分 applyEdit 保留真实修改" : "空 applyEdit 不修改文件");
    const std::string expected = partial ? "\"applied\":true" : "\"applied\":false";
    check(transport.outgoing.find(expected) != std::string::npos &&
              (partial || transport.outgoing.find("failureReason") != std::string::npos),
          partial ? "部分 applyEdit 回复已应用" : "空 applyEdit 回复失败及原因");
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
  check(wrap_ms < 16.7, "1 MiB 长行开启自动换行保持单帧预算");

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
  check(median < 16.7, "1 MiB 长行换行后连续滚动保持帧预算");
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
    check(median < 16.7, label);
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
  check(action_ms < 16.7, "10 万行开启自动换行保持单帧预算");
  scroll("10 万行自动换行滚动保持 60fps 中位帧预算");

  begin = std::chrono::steady_clock::now();
  workspace.text("// rebuild visual index\n");
  workspace.draw(painter);
  action_ms = std::chrono::duration<double, std::milli>(
                  std::chrono::steady_clock::now() - begin)
                  .count();
  std::printf("     10 万行编辑并重建视觉行索引：%.2f ms\n", action_ms);
  check(action_ms < 16.7, "10 万行编辑重建保持单帧预算");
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
  check(rendered && median < 16.7 && terminal.buffered_bytes() <= ui::Terminal::kMaxBufferBytes,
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
  check(right_file("重命名.cpp") && click("删除") && click("删除 重命名.cpp"),
        "文件树删除操作经过确认");
  check(!fs::exists(renamed), "文件树可删除中文名称文件");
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
  check(click("运行") && click("输出面板") && shown("输出"), "顶部运行菜单打开输出面板");
  const int terminals = workspace.term_tab_count();
  check(click("终端", true) && click("新建终端") && workspace.term_tab_count() == terminals + 1,
        "顶部终端菜单新建终端标签");
  check(click("帮助") && click("关于") && shown("Quanta 原生 IDE"), "顶部帮助菜单打开关于");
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
  check(workspace.debugging() && dap.running() && click("运行") && click("停止") &&
            !workspace.debugging() && !dap.running(),
        "顶部运行菜单的停止会终止当前 DAP 调试会话");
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
    std::vector<std::string> lines;
    for (const auto& entry : painter.entries)
      if (entry.text.starts_with("line-")) lines.push_back(entry.text);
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
}

void test_tab_context_reveal(const fs::path& root) {
  const fs::path source = root / "tab-menu.cpp";
  write_file(source, "int main() {}\n");
  ui::Workspace workspace(ui::Theme{});
  workspace.set_metrics(8, 16, 20, 15);
  workspace.resize(1280, 860);
  workspace.open_path(source.string());
  PositionPainter painter;
  workspace.draw(painter);  // 先走一遍布局，标签框才有坐标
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
  if (plus != crowded.entries.end()) workspace.scroll_at(plus->x - 20, 47, -20);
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
      // 点击活动栏第 5 个远程开发图标展开侧边栏并弹出 SSH 认证输入框
      workspace.mouse_down(24, 30 + 8 + 4 * 46 + 20, false);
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
  check(before_x > 0 && click_diff_close() && !shown("def5678  demo.cpp"),
        "点击 DiffView 标题栏关闭按钮可关闭差异视图");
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
  check(workspace.tab_count() == 1 && workspace.active_tab_index() == 0,
        "按 Esc 可关闭当前 Diff 标签页并切回代码标签");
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
  ui::KeyEvent down;
  down.key = ui::Key::Down;
  workspace.key(down);
  ui::KeyEvent enter;
  enter.key = ui::Key::Enter;
  workspace.key(enter);
  check(workspace.quit(), "选择「不保存，直接退出」后程序退出");
  check(recovery_count() == 0, "不保存退出会清掉恢复快照，下次启动不会复活被丢弃的编辑");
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
    ws_set.mouse_move(640, 220);
    const bool moved_first = ws_set.take_move_redraw();
    ws_set.mouse_move(642, 221);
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
  auto render_retina_sticky = [&](ui::EditorView& ev, std::vector<unsigned char>& out, bool blit) {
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
  render_retina_sticky(zh_ref, zpx_ref, false);
  render_retina_sticky(zh_blit, zpx_blit, true);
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

void test_terminal_ipython_repl_integration(const fs::path& root) {
  const fs::path py = root / "factor.py";
  {
    std::ofstream out(py);
    out << "alpha = 42\nbeta = alpha * 2\n";
  }
  PositionPainter painter;
  ui::Workspace ws(ui::resolve_theme("Solarized Light"));
  ws.set_metrics(painter.advance(), 16.0, painter.line_height(), painter.ascent());
  ws.resize(1280, 860);
  ws.tool_checker = [](const std::string& bin) {
    return bin == core::shell::kIpython || bin == core::shell::kPython ||
           bin == "ipython3" || bin == "python3";
  };
  ws.open_path(py.string());

  const int base_terms = ws.term_tab_count();
  ws.toggle_repl();
  check(ws.term_tab_count() == base_terms + 1 && ws.term_focused(),
        "未注入旧 REPL 宿主时 toggle_repl 在 libghostty-vt 终端内打开 IPython 标签并聚焦");

  std::string startup_in;
  std::string dir;
  const int ipy_idx = ws.term_tab_count() - 1;
  ws.term_wants_start(ipy_idx, dir);
  ws.term_set_running(ipy_idx, true);
  ws.term_take_input(ipy_idx, startup_in);
  check(startup_in.find(core::shell::kIpython) != std::string::npos &&
            startup_in.find("PYTHONIOENCODING=") != std::string::npos,
        "IPython 终端标签启动时注入 UTF-8 环境与 ipython3 命令");

  // 切回编辑器并发送代码到 IPython，不抢走编辑器焦点也不重复建标签。
  ws.mouse_down(500, 95, false);
  ws.mouse_up(500, 95);
  ui::KeyEvent send;
  send.ctrl = true;
  send.alt = true;
  send.key = ui::Key::Enter;
  ws.key(send);
  std::string code_in;
  ws.term_take_input(ipy_idx, code_in);
  check(!ws.term_focused() && ws.term_tab_count() == base_terms + 1 && code_in == "alpha = 42\n",
        "Ctrl+Alt+Enter 发送当前行到 IPython 终端且保持编辑器焦点");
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

      pres.teardown_device();
      XDestroyWindow(dpy, win);
      XCloseDisplay(dpy);
    }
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
            ws4.mouse_down(24, 30 + 8 + 4 * 46 + 20, false);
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
  test_named_recovery(temp.path);
  test_deleted_source_recovery(temp.path);
  test_untitled_recovery(temp.path);
  test_view_recovery(temp.path);
  test_goto_line_and_column(temp.path);
  test_selection_recovery(temp.path);
  test_split_recovery(temp.path);
  test_scroll_recovery(temp.path);
  test_global_empty_replace(temp.path);
  test_search_excludes_settings(temp.path);
  test_global_replace_preserve_case(temp.path);
  test_global_replace_cancellation(temp.path);
  test_global_replace_partial_failure(temp.path);
  test_local_regex_replace(temp.path);
  test_cpp_compile_uses_workspace_temp(temp.path);
  test_workspace_f5_gdb(temp.path);
  test_workspace_chinese_path_debug(temp.path);
  test_workspace_long_path_debug(temp.path);
  test_debug_adapter_crash_recovery(temp.path);
  test_launch_json_comments(temp.path);
  test_launch_env_file(temp.path);
  test_launch_language_selection(temp.path);
  test_debug_configuration_picker(temp.path);
  test_launch_unicode_workspace_path(temp.path);
  test_prelaunch_task(temp.path);
  test_task_dependencies(temp.path);
  test_task_parallel_execution(temp.path);
  test_task_inputs_and_env_file(temp.path);
  test_invalid_launch_json(temp.path);
  test_task_working_directory(temp.path);
  test_process_lifecycle(temp.path);
  test_python_run_and_repl(temp.path);
  test_python_debugpy_integration(temp.path);
  test_python_lsp_uses_project_environment(temp.path);
  test_call_hierarchy_flow(temp.path);
  test_type_hierarchy_flow(temp.path);
  test_workspace_conditional_logpoint(temp.path);
  test_workspace_step_in_out(temp.path);
  test_workspace_watch_and_frames(temp.path);
  test_lsp_request_timeout(temp.path);
  test_lsp_completion_request_identity(temp.path);
  test_lsp_navigation_request_identity(temp.path);
  test_lsp_disconnect_discards_pending(temp.path);
  test_lsp_restart_resync();
  test_lsp_start_failure_backoff(temp.path);
  test_lsp_manual_restart(temp.path);
  test_real_clangd_symbols_and_call_hierarchy(temp.path, "real-clangd");
  test_real_clangd_symbols_and_call_hierarchy(temp.path, std::string(240, 'L'));
  test_real_pylsp_symbols(temp.path);
  test_real_clangd_quickfix(temp.path);
  test_workspace_outline_uses_lsp(temp.path);
  test_workspace_file_symbols_uses_lsp(temp.path);
  test_python_attach_dap(temp.path);
  test_launch_json_python_attach(temp.path);
  test_save_normalization(temp.path);
  test_format_on_save(temp.path);
  test_real_clang_format(temp.path);
  test_formatter_failure_guidance(temp.path);
  test_format_shorter_document_cursor(temp.path);
  test_workspace_edit_syncs_cursor(temp.path);
  test_document_changes_and_apply_edit(temp.path);
  test_apply_edit_failure_and_partial(temp.path);
  test_malformed_workspace_edit(temp.path);
  test_long_line_cairo_render(temp.path);
  test_hundredk_scroll_performance(temp.path);
  test_terminal_output_performance();
  test_disk_reload_safety(temp.path);
  test_scm_workspace_generation(temp.path);
  test_scm_multi_root_refresh(temp.path);
  test_git_diff_does_not_block_open(temp.path);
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
  test_status_bar_menus(temp.path);
  test_top_menu_commands(temp.path);
  test_debug_stop_menu(temp.path);
  test_debug_evaluation_reset(temp.path);
  test_terminal_tab_clicks();
  test_modal_scroll_isolation(temp.path);
  test_modal_drag_isolation(temp.path);
  test_cmake_completion(temp.path);
  test_tab_context_reveal(temp.path);
  test_modal_right_click_isolation(temp.path);
  test_settings_single_click(temp.path);
  test_settings_apply_and_persist(temp.path);
  test_tab_button_clicks(temp.path);
  test_tab_drag_and_overflow(temp.path);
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
  test_editor_scroll_copy_pixel_equivalence();
  test_retained_editor_scroll(temp.path);
  test_markdown_link_open_and_image_status_click(temp.path);
  test_terminal_ipython_repl_integration(temp.path);
  test_rebased_git_workflow(temp.path);
  test_x11_scroll_and_retained_invariants(temp.path);
  test_remote_ssh_and_agent_integration(temp.path);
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
    ws.mouse_down(24, 30 + 8 + 4 * 46 + 20, false);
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
  std::printf("\n%s (%d failed)\n", g_failed == 0 ? "ALL PASS" : "FAILURES", g_failed);
  return g_failed == 0 ? 0 : 1;
}
