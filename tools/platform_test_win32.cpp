// 平台层自测：进程管道 / ConPTY / 端口 / 编码转换 / 同步 exec。
// 这些是不依赖窗口的部分，可以在没有交互桌面的会话里跑。
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

#include "core/dap_client.h"
#include "core/file.h"
#include "core/shell.h"
#include "platform/encoding.h"
#include "platform/file_ops.h"
#include "platform/watch.h"
#include "platform/path_alias.h"
#include "platform/exec.h"
#include "platform/ports.h"
#include "platform/process.h"
#include "platform/shell.h"
#include "platform/subprocess.h"
#include "platform/win32/dialogs.h"
#include "platform/win32/drop_files.h"

namespace {

namespace fs = std::filesystem;

int g_failed = 0;

void check(bool ok, const char* what) {
  std::printf("%s %s\n", ok ? "PASS" : "FAIL", what);
  if (!ok) ++g_failed;
}

void test_exec() {
  const platform::ExecResult r = platform::exec("echo hello-exec");
  check(r.code == 0, "exec 退出码 0");
  check(r.out.find("hello-exec") != std::string::npos, "exec 抓到 stdout");
}

void test_process_stream() {
  platform::ProcessHost p;
  p.start("echo out-line & echo err-line 1>&2");
  std::string all;
  for (int i = 0; i < 200; ++i) {
    all += p.take_output();
    const int code = p.poll();
    if (code >= 0) break;
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
  }
  all += p.take_output();
  check(!p.running(), "进程已退出");
  check(all.find("out-line") != std::string::npos, "stdout 收到了");
  // stderr 合并进同一条流：这是编辑器输出面板的前提
  check(all.find("err-line") != std::string::npos, "stderr 已合并");
}

void test_process_stdin() {
  // cmd 的 set /p 在无控制台会话里行为不稳；用 python 当读取端，验证的是管道本身。
  platform::ProcessHost p;
  p.start("python -u -c \"import sys;print('GOT:'+sys.stdin.readline().strip(),flush=True)\"");
  std::this_thread::sleep_for(std::chrono::milliseconds(1200));
  p.write("hello-stdin\r\n");
  std::string all;
  for (int i = 0; i < 200; ++i) {
    all += p.take_output();
    if (all.find("GOT:") != std::string::npos) break;
    std::this_thread::sleep_for(std::chrono::milliseconds(30));
  }
  check(all.find("GOT:hello-stdin") != std::string::npos, "write() 写进了子进程 stdin");
}

void test_subprocess_lsp() {
  // LSP 就是「写 JSON、读 JSON」的双向管道；用 python 回显验证两个方向都通。
  // 不用 more 之类的控制台工具：它们的行为依赖是否连着终端，测不稳。
  platform::Subprocess s;
  const bool started = s.start(
      "python -u -c \"import sys;[print('ECHO:'+l.strip(),flush=True) for l in sys.stdin]\"", "");
  check(started, "Subprocess 启动");
  if (!started) return;
  std::this_thread::sleep_for(std::chrono::milliseconds(1200));
  s.write("{\"jsonrpc\":\"2.0\"}\r\n");
  std::string got;
  for (int i = 0; i < 200; ++i) {
    got += s.read_available();
    if (got.find("ECHO:{\"jsonrpc\":\"2.0\"}") != std::string::npos) break;
    std::this_thread::sleep_for(std::chrono::milliseconds(30));
  }
  check(got.find("ECHO:{\"jsonrpc\":\"2.0\"}") != std::string::npos, "Subprocess 双向通信");
  s.stop();
}

void test_subprocess_exit_state() {
  platform::Subprocess live;
  const bool live_started = live.start("python -u -c \"import time;time.sleep(30)\"", "");
  check(live_started, "长生命周期子进程启动");
  if (live_started) {
    std::this_thread::sleep_for(std::chrono::milliseconds(800));
    check(live.alive(), "子进程运行期间 alive() 为真");
    live.stop();
    check(!live.alive(), "stop() 之后 alive() 为假");
  }

  platform::Subprocess quick;
  check(quick.start("cmd /d /c exit 7", ""), "短命子进程启动");
  bool exited = false;
  for (int i = 0; i < 300; ++i) {
    if (!quick.alive()) {
      exited = true;
      break;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
  }
  check(exited, "子进程自行退出后 alive() 变为假");
  quick.stop();  // 已经退出再 stop 不能崩溃，也不能误杀复用的 pid。

  // 端到端：适配器进程启动后立刻退出，DAP 客户端必须报断开而不是一直「运行中」。
  core::DapClient dap;
  dap.attach(std::make_unique<platform::Subprocess>());
  int disconnects = 0;
  dap.on_disconnect = [&] { ++disconnects; };
  const bool started = dap.start("cmd /d /c exit 3", "");
  check(started, "会立刻退出的适配器进程启动");
  for (int i = 0; i < 300 && disconnects == 0; ++i) {
    dap.pump();
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
  }
  check(disconnects == 1, "真实适配器退出触发 on_disconnect");
  check(!dap.running(), "适配器退出后 DAP 不再报告运行中");
  dap.stop();
}

void test_subprocess_tree_kill() {
  platform::Subprocess s;
  const bool started = s.start(
      "python -u -c \"import subprocess,sys,time;p=subprocess.Popen([sys.executable,'-c',"
      "'import time;time.sleep(60)']);print(p.pid,flush=True);time.sleep(60)\"",
      "");
  check(started, "进程树清理测试启动");
  if (!started) return;
  std::string out;
  for (int i = 0; i < 500; ++i) {
    out += s.read_available();
    if (!out.empty()) break;
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
  }
  const unsigned long child_pid = out.empty() ? 0 : std::strtoul(out.c_str(), nullptr, 10);
  check(child_pid != 0, "拿到子进程派生的孙进程 pid");
  if (child_pid == 0) {
    s.stop();
    return;
  }
  HANDLE child = ::OpenProcess(SYNCHRONIZE, FALSE, static_cast<DWORD>(child_pid));
  check(child != nullptr, "孙进程句柄可打开");
  s.stop();
  const DWORD waited = child ? ::WaitForSingleObject(child, 3000) : WAIT_FAILED;
  if (child) ::CloseHandle(child);
  check(waited == WAIT_OBJECT_0, "停止适配器时 Job Object 连孙进程一起结束");
}

void test_ascii_alias_dir() {
  std::error_code ec;
  const fs::path base = fs::temp_directory_path() / "quanta-alias-test";
  fs::remove_all(base, ec);
  fs::create_directories(base / "中文目录", ec);
  check(!ec, "创建含中文的测试目录");
  const fs::path real = base / "中文目录";
  const std::string alias = platform::ascii_alias_dir(real.string());
  check(!alias.empty(), "为非 ASCII 目录创建 ASCII 影子路径");
  if (alias.empty()) return;
  bool all_ascii = true;
  for (const char ch : alias)
    if (static_cast<unsigned char>(ch) >= 0x80) all_ascii = false;
  check(all_ascii, "影子路径本身是纯 ASCII");
  check(platform::ascii_alias_dir(real.string()) == alias, "同一目录复用同一个影子路径");

  {
    std::ofstream out(fs::path(alias) / "probe.txt", std::ios::binary);
    out << "alias-ok";
  }
  check(fs::exists(real / "probe.txt"), "通过影子路径写入能落到真实目录");
  const std::string mapped = platform::alias_to_real(alias + "/probe.txt");
  check(fs::exists(fs::path(mapped)), "影子路径能还原成可访问的真实路径");
  check(platform::alias_to_real("C:/definitely/not/an/alias") == "C:/definitely/not/an/alias",
        "非影子路径原样返回");
  platform::exec("cmd /c rmdir \"" + alias + "\"");
  fs::remove_all(base, ec);
}

void test_long_path_list_and_remove() {
  std::error_code ec;
  const fs::path base = fs::temp_directory_path() / "quanta-long-io";
  const std::string long_dir = core::from_path(base) + "/" + std::string(240, 'P');
  // 清理上一轮可能残留的超长目录：std::filesystem::remove_all 对超长路径会卡死，
  // 这里用平台自己的 remove_tree。
  platform::remove_tree(long_dir);
  fs::create_directories(base, ec);
  fs::create_directories(core::io_path(long_dir), ec);
  check(!ec, "平台长路径目录可创建");
  if (ec) return;
  check(core::write_all(long_dir + "/child.txt", "x"), "长路径子文件可写");
  const std::vector<core::DirEntry> entries = platform::list_dir(long_dir);
  bool found = false;
  for (const core::DirEntry& entry : entries)
    if (entry.name == "child.txt" && !entry.dir) found = true;
  check(found && entries.size() == 1, "平台 list_dir 能列出超长路径目录内容");
  check(platform::remove_tree(long_dir), "平台 remove_tree 能删除超长路径目录");
  check(!fs::exists(core::io_path(long_dir), ec), "remove_tree 之后目录不存在");
  // 不能用 remove_all：路径里只要还有超长项，libstdc++ 就可能卡死。
  fs::remove(base, ec);
}

void test_directory_watcher() {
  std::error_code ec;
  const fs::path dir = fs::temp_directory_path() / "quanta-watch-test";
  fs::remove_all(dir, ec);
  fs::create_directories(dir, ec);
  platform::DirectoryWatcher watcher;
  std::atomic<int> events{0};
  const bool started = watcher.start(core::from_path(dir), [&] { ++events; });
  check(started, "目录监听可以启动");
  if (!started) return;
  check(watcher.running(), "目录监听线程在运行");
  std::this_thread::sleep_for(std::chrono::milliseconds(300));  // 等 ReadDirectoryChangesW 挂上
  check(core::write_all(core::from_path(dir / "a.txt"), "x"), "监听测试写文件");
  for (int i = 0; i < 100 && events.load() == 0; ++i)
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
  check(events.load() > 0, "新建文件会触发目录监听");
  const int before = events.load();
  check(core::write_all(core::from_path(dir / "a.txt"), "yy"), "监听测试改文件");
  for (int i = 0; i < 100 && events.load() == before; ++i)
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
  check(events.load() > before, "修改文件会触发目录监听");
  watcher.stop();
  check(!watcher.running(), "stop 之后监听线程退出");
  platform::remove_tree(core::from_path(dir));
}

void test_sync_file() {
  std::error_code ec;
  const fs::path dir = fs::temp_directory_path() / "quanta-sync-test";
  fs::create_directories(dir, ec);
  const fs::path file = dir / "sync.txt";
  {
    std::ofstream out(file, std::ios::binary);
    out << "sync-me";
  }
  bool threw = false;
  try {
    platform::sync_file(core::from_path(file));
  } catch (const std::exception&) {
    threw = true;
  }
  check(!threw, "sync_file 能刷普通文件");
  bool missing_rejected = false;
  try {
    platform::sync_file(core::from_path(dir / "missing.txt"));
  } catch (const std::exception&) {
    missing_rejected = true;
  }
  check(missing_rejected, "sync_file 对不存在的文件明确报错");
  fs::remove_all(dir, ec);
}

void test_conpty() {
  platform::Shell sh;
  if (!sh.start("")) {
    std::printf("SKIP ConPTY 不可用\n");
    return;
  }
  check(sh.running(), "ConPTY shell 起来了");
  std::this_thread::sleep_for(std::chrono::milliseconds(800));
  sh.write("echo quanta-pty-marker\r\n");
  std::string out;
  for (int i = 0; i < 120; ++i) {
    out += sh.read();
    if (out.find("quanta-pty-marker") != std::string::npos && out.find("quanta-pty-marker\r\n") != std::string::npos)
      break;
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
  }
  // 失败时保留可读的原始输出，区分「没启动」「没输入」和「读不到输出」。
  std::printf("     ConPTY output (%zu bytes)=", out.size());
  for (const unsigned char c : out) {
    if (c >= 32 && c < 127) std::putchar(c);
    else std::printf("\\x%02X", c);
  }
  std::printf("\n");
  check(out.find("quanta-pty-marker") != std::string::npos, "ConPTY 收到输出");
  sh.stop();
  check(!sh.running(), "ConPTY 已停止");
}

void test_ports() {
  // 临时开一个监听端口，看扫描能不能看见自己
  platform::ProcessHost p;
  p.start("python -c \"import socket,time;s=socket.socket();s.bind(('127.0.0.1',45999));"
          "s.listen(1);time.sleep(6)\"");
  std::this_thread::sleep_for(std::chrono::milliseconds(1500));
  const auto ports = platform::list_listen_ports();
  bool found = false;
  for (const auto& info : ports)
    if (info.port == 45999) found = true;
  std::printf("     监听端口数=%zu\n", ports.size());
  check(found, "扫到了自己开的 45999 端口");
  for (const auto& info : ports) {
    if (info.port == 45999) {
      std::printf("     addr=%s pid=%d proc=%s\n", info.address.c_str(), info.pid, info.process.c_str());
      check(!info.process.empty(), "端口对应的进程名可读");
    }
  }
  p.kill();
}

void test_gdb_dap() {
  namespace fs = std::filesystem;
  if (platform::exec("gdb --version").code != 0) {
    std::printf("SKIP GDB 不可用\n");
    return;
  }
  const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
  const fs::path root = fs::temp_directory_path() / ("quanta-dap-" + std::to_string(stamp));
  fs::create_directories(root);
  const fs::path source = root / "dap-smoke.cpp";
  const fs::path program = root / "dap-smoke.exe";
  {
    std::ofstream out(source, std::ios::binary | std::ios::trunc);
    out << "int main() {\n  int value = 42;\n  value++;\n  return value - 43;\n}\n";
  }
  const auto quote = [](const fs::path& path) { return "\"" + path.string() + "\""; };
  const auto build = platform::exec("set \"TMPDIR=" + root.string() + "\"&&set \"TEMP=" + root.string() +
                                    "\"&&set \"TMP=" + root.string() +
                                    "\"&&g++ -std=c++17 -O0 -g -o " + quote(program) + " " + quote(source));
  check(build.code == 0, "真实 DAP 测试程序编译");
  if (build.code != 0) {
    std::printf("%s\n", build.out.c_str());
    return;
  }

  core::DapClient dap;
  dap.attach(std::make_unique<platform::Subprocess>());
  bool stopped = false;
  bool variables_ok = false;
  bool evaluate_ok = false;
  bool terminated = false;
  dap.on_ready = [&] {
    dap.set_breakpoints(source.string(), {{3, "", ""}});
    dap.configuration_done();
  };
  dap.on_stopped = [&](const std::string&, int, const std::string&) { stopped = true; };
  dap.on_stack = [&](const std::vector<core::DapFrame>& frames) {
    stopped = stopped && !frames.empty() && frames.front().line == 3 &&
              fs::path(frames.front().path).filename() == "dap-smoke.cpp";
  };
  dap.on_variables = [&](const std::vector<core::DapVar>& vars) {
    for (const auto& var : vars)
      if (var.name == "value" && var.value.find("42") != std::string::npos) variables_ok = true;
    if (variables_ok) dap.evaluate("value");
  };
  dap.on_evaluate = [&](const std::string& value) {
    evaluate_ok = value.find("42") != std::string::npos;
    if (evaluate_ok) dap.continue_();
  };
  dap.on_terminated = [&] { terminated = true; };
  const bool started = dap.start("gdb -q --interpreter=dap", root.string());
  check(started, "真实 GDB DAP 启动");
  if (started) {
    dap.launch(program.string(), root.string());
    for (int i = 0; i < 1500 && !terminated; ++i) {
      dap.pump();
      std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
  }
  check(stopped, "GDB DAP 命中断点并返回调用栈");
  check(variables_ok, "GDB DAP 局部变量值正确");
  check(evaluate_ok, "GDB DAP 表达式求值正确");
  check(terminated, "GDB DAP 继续后正常退出");
  dap.stop();
  std::error_code ec;
  fs::remove_all(root, ec);
}

void test_file_replacement() {
  namespace fs = std::filesystem;
  const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
  const fs::path root = fs::temp_directory_path() / ("quanta-文件替换-" + std::to_string(stamp));
  fs::create_directories(root);
  const auto write = [](const fs::path& path, const std::string& text) {
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    out << text;
  };
  const auto read = [](const fs::path& path) {
    std::ifstream in(path, std::ios::binary);
    return std::string(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
  };

  const fs::path temp = root / "临时文件.txt";
  const fs::path target = root / "正式 文件.txt";
  write(target, "old");
  write(temp, "new");
  platform::replace_file(temp.string(), target.string());
  check(read(target) == "new", "系统替换覆盖中文路径已有文件");
  check(!fs::exists(temp), "系统替换成功后临时文件已移动");

  const fs::path fresh = root / "首次保存.txt";
  write(temp, "fresh");
  platform::replace_file(temp.string(), fresh.string());
  check(read(fresh) == "fresh", "系统替换支持首次保存新文件");

  bool rejected = false;
  try {
    platform::replace_file(temp.string(), target.string());
  } catch (const std::runtime_error&) {
    rejected = true;
  }
  check(rejected && read(target) == "new", "系统替换失败保留正式文件");
  std::error_code ec;
  fs::remove_all(root, ec);
}

void test_drop_files() {
  const std::vector<std::wstring> expected{L"D:\\开发\\第一个.cpp", L"C:\\tmp\\second.py"};
  size_t bytes = sizeof(DROPFILES) + sizeof(wchar_t);
  for (const std::wstring& path : expected) bytes += (path.size() + 1) * sizeof(wchar_t);
  HDROP storage = static_cast<HDROP>(::GlobalAlloc(GHND, bytes));
  if (!storage) {
    check(false, "HDROP 拖放枚举保留多个中文 UTF-16 路径");
    return;
  }
  DROPFILES* layout = static_cast<DROPFILES*>(::GlobalLock(storage));
  layout->pFiles = sizeof(DROPFILES);
  layout->fWide = TRUE;
  wchar_t* at = reinterpret_cast<wchar_t*>(layout + 1);
  for (const std::wstring& path : expected) {
    path.copy(at, path.size());
    at += path.size() + 1;
  }
  ::GlobalUnlock(storage);
  const std::vector<std::wstring> actual = platform::query_dropped_files(storage);
  ::GlobalFree(storage);
  check(actual == expected, "HDROP 拖放枚举保留多个中文 UTF-16 路径");
}

struct NativeDialogWatch {
  std::wstring wanted;
  std::wstring title;
  std::atomic<bool> observed{false};
  std::atomic<bool> finished{false};  // 平台调用已经返回，监听线程不要继续等
  std::wstring select_path;
  std::wstring controls;
  HWND action_button = nullptr;
  bool folder = false;
  bool save = false;
  bool give_up = false;
  bool clicked = false;  // 已经点过确定/取消，别每轮重复点
};

/// 文件对话框在另一个线程的模态循环里创建，只能靠枚举窗口把它找出来。
/// 不能只按标题匹配：Windows 10 的 IFileOpenDialog 顶层窗口 GetWindowTextW 为空
/// （标题画在 DirectUI 内部），按 "打开文件" 永远找不到，监听线程会一直空转到超时。
HWND find_dialog_window(const std::wstring& wanted) {
  struct Scan {
    const std::wstring* wanted;
    HWND fallback;
    HWND exact;
  } scan{&wanted, nullptr, nullptr};
  ::EnumWindows(
      [](HWND hwnd, LPARAM data) -> BOOL {
        auto& scan = *reinterpret_cast<Scan*>(data);
        if (!::IsWindowVisible(hwnd)) return TRUE;
        DWORD process = 0;
        ::GetWindowThreadProcessId(hwnd, &process);
        if (process != ::GetCurrentProcessId()) return TRUE;
        wchar_t cls[64]{};
        ::GetClassNameW(hwnd, cls, 64);
        if (std::wstring_view(cls) != L"#32770") return TRUE;
        if (!scan.fallback) scan.fallback = hwnd;
        wchar_t text[256]{};
        ::GetWindowTextW(hwnd, text, 256);
        if (*scan.wanted == text) {
          scan.exact = hwnd;
          return FALSE;
        }
        return TRUE;
      },
      reinterpret_cast<LPARAM>(&scan));
  return scan.exact ? scan.exact : scan.fallback;
}

/// 对话框里再弹「覆盖确认 / 路径不存在」这类嵌套模态时，主线程会一直等它，
/// 自动化就再也点不动了；发现别的 #32770 先按掉。
void dismiss_nested_modal(HWND dialog) {
  struct Scan {
    HWND dialog;
    HWND found;
  } scan{dialog, nullptr};
  ::EnumWindows(
      [](HWND hwnd, LPARAM data) -> BOOL {
        auto& scan = *reinterpret_cast<Scan*>(data);
        if (hwnd == scan.dialog || !::IsWindowVisible(hwnd)) return TRUE;
        DWORD process = 0;
        ::GetWindowThreadProcessId(hwnd, &process);
        if (process != ::GetCurrentProcessId()) return TRUE;
        wchar_t cls[64]{};
        ::GetClassNameW(hwnd, cls, 64);
        if (std::wstring_view(cls) != L"#32770") return TRUE;
        scan.found = hwnd;
        return FALSE;
      },
      reinterpret_cast<LPARAM>(&scan));
  if (!scan.found) return;
  ::PostMessageW(scan.found, WM_CLOSE, 0, 0);
}

HWND find_dialog_edit(HWND dialog) {
  HWND combo = ::FindWindowExW(dialog, nullptr, L"ComboBoxEx32", nullptr);
  HWND inner = combo ? ::FindWindowExW(combo, nullptr, L"ComboBox", nullptr) : nullptr;
  HWND edit = inner ? ::FindWindowExW(inner, nullptr, L"Edit", nullptr) : nullptr;
  if (!edit) edit = ::FindWindowExW(dialog, nullptr, L"Edit", nullptr);
  if (!edit) {
    ::EnumChildWindows(
        dialog,
        [](HWND child, LPARAM data) -> BOOL {
          wchar_t name[128]{};
          ::GetClassNameW(child, name, 128);
          if (std::wstring_view(name) != L"Edit") return TRUE;
          *reinterpret_cast<HWND*>(data) = child;
          return FALSE;
        },
        reinterpret_cast<LPARAM>(&edit));
  }
  return edit;
}

void collect_dialog_controls(HWND dialog, NativeDialogWatch& state) {
  struct Ack {
    NativeDialogWatch* state;
  } ack{&state};
  ::EnumChildWindows(
      dialog,
      [](HWND child, LPARAM data) -> BOOL {
        auto& ack = *reinterpret_cast<Ack*>(data);
        wchar_t name[128]{};
        wchar_t text[256]{};
        ::GetClassNameW(child, name, 128);
        ::GetWindowTextW(child, text, 256);
        ack.state->controls += name;
        ack.state->controls += L"[";
        ack.state->controls += text;
        ack.state->controls += L"];";
        const std::wstring_view label(text);
        const bool action =
            ack.state->save ? label.find(L"保存") != std::wstring_view::npos ||
                                  label.find(L"Save") != std::wstring_view::npos
            : ack.state->folder
                ? label.find(L"选择") != std::wstring_view::npos ||
                      label.find(L"Select") != std::wstring_view::npos
                : label.find(L"打开") != std::wstring_view::npos ||
                      label.find(L"Open") != std::wstring_view::npos;
        if (std::wstring_view(name) == L"Button" && action && ack.state->action_button == nullptr)
          ack.state->action_button = child;
        return TRUE;
      },
      reinterpret_cast<LPARAM>(&ack));
}

std::string drive_native_dialog(bool folder, bool save, bool& observed,
                                std::wstring& observed_title, std::wstring select_path = {},
                                std::wstring* controls_out = nullptr) {
  NativeDialogWatch state{save ? L"另存为" : folder ? L"打开文件夹" : L"打开文件",
                          {},
                          false,
                          false,
                          std::move(select_path),
                          {},
                          nullptr,
                          folder,
                          save,
                          false,
                          false};
  // 全程只 PostMessage：SendMessage 会被对话框里的嵌套模态卡住，主线程跟着一起挂死。
  std::thread watcher([&] {
    const auto start = std::chrono::steady_clock::now();
    HWND dialog = nullptr;
    while (true) {
      if (!::IsWindow(dialog)) dialog = find_dialog_window(state.wanted);
      if (::IsWindow(dialog)) {
        state.observed.store(true);
        if (state.title.empty()) {
          wchar_t title[256]{};
          ::GetWindowTextW(dialog, title, 256);
          state.title = title;
        }
        dismiss_nested_modal(dialog);
        if (!state.clicked && ::IsWindow(dialog)) {
          if (state.select_path.empty()) {
            // Vista 起的 IFileDialog 对 WM_COMMAND IDCANCEL 不一定买账，WM_CLOSE 实测可靠。
            ::PostMessageW(dialog, WM_CLOSE, 0, 0);
            state.clicked = true;
          } else if (HWND edit = find_dialog_edit(dialog)) {
            collect_dialog_controls(dialog, state);
            // 直接写文件名框，再点「打开」；点按钮同样只 post，不阻塞。
            ::SetWindowTextW(edit, state.select_path.c_str());
            if (state.action_button)
              ::PostMessageW(state.action_button, BM_CLICK, 0, 0);
            else
              ::PostMessageW(dialog, WM_COMMAND, IDOK, 0);
            state.clicked = true;
          }
        }
      }
      if (dialog && !::IsWindow(dialog)) break;
      if (state.finished.load()) break;  // 对话框调用已经返回，没必要再等
      const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
                               std::chrono::steady_clock::now() - start)
                               .count();
      // 点了确定还关不掉：强制关窗，让测试以失败收场而不是把 CI 挂满 10 分钟。
      if (dialog && ::IsWindow(dialog) && elapsed > 8000)
        ::PostMessageW(dialog, WM_CLOSE, 0, 0);
      if (elapsed > 20000) {
        state.give_up = true;
        std::fflush(stdout);
        std::fprintf(stderr, "     原生对话框 %s在 20 秒内没关掉，直接退出（避免挂满 CI 超时）\n",
                     dialog ? "" : "根本没找到（窗口不可见或桌面不可交互）");
        std::fflush(stderr);
        std::_Exit(2);
      }
      std::this_thread::sleep_for(std::chrono::milliseconds(50));
    }
    if (dialog && ::IsWindow(dialog)) ::PostMessageW(dialog, WM_CLOSE, 0, 0);
  });
  std::string result =
      folder ? platform::pick_folder_dialog(nullptr, {})
             : platform::pick_file_dialog(
                   nullptr, save, core::from_path(std::filesystem::path(select_path)));
  state.finished.store(true);
  watcher.join();
  observed = state.observed.load();
  observed_title = state.title;
  if (controls_out) *controls_out = state.controls;
  return result;
}

void test_native_dialogs() {
  // GitHub runner 上没有可交互桌面，原生对话框自动化跑不通会把 job 拖满 10 分钟；
  // CI 里用环境变量跳过，Windows 真机上仍然照常跑。
  if (const char* skip = std::getenv("QUANTA_SKIP_NATIVE_DIALOGS"); skip && *skip == '1') {
    std::printf("SKIP 原生对话框用例（QUANTA_SKIP_NATIVE_DIALOGS=1）\n");
    return;
  }
  namespace fs = std::filesystem;
  bool observed = false;
  std::wstring title;
  const std::string file = drive_native_dialog(false, false, observed, title);
  // Windows 10 的 IFileOpenDialog 顶层窗口标题为空（标题在 DirectUI 内部绘制），
  // 所以这里只断言窗口确实出现过；标题有值时必须匹配。
  check(observed && (title.empty() || title == L"打开文件") && file.empty(),
        "真实原生打开文件窗口出现且取消返回空结果");
  observed = false;
  title.clear();
  const std::string folder = drive_native_dialog(true, false, observed, title);
  check(observed && (title.empty() || title == L"打开文件夹") && folder.empty(),
        "真实原生打开文件夹窗口出现且取消返回空结果");

  const fs::path target = fs::current_path() / "build" / "agent" /
                          core::to_path("原生 测试.txt");
  {
    std::ofstream out(target, std::ios::binary | std::ios::trunc);
    out << "native selection\n";
  }
  observed = false;
  title.clear();
  std::wstring controls;
  const std::string selected =
      drive_native_dialog(false, false, observed, title, target.wstring(), &controls);
  std::error_code ec;
  const bool opened = observed && !selected.empty() &&
                      fs::equivalent(core::to_path(selected), target, ec) && !ec;
  if (!opened)
    std::fprintf(stderr, "     原生控件=[%ls]，返回=[%s]\n", controls.c_str(), selected.c_str());
  check(opened, "原生打开窗口写入中文路径并返回选中的真实文件");
  fs::remove(target, ec);

  const fs::path directory = fs::current_path() / "build" / "agent" /
                             core::to_path("原生 文件夹");
  fs::create_directories(directory);
  observed = false;
  title.clear();
  controls.clear();
  const std::string selected_folder =
      drive_native_dialog(true, false, observed, title, directory.wstring(), &controls);
  ec.clear();
  const bool folder_opened = observed && !selected_folder.empty() &&
                             fs::equivalent(core::to_path(selected_folder), directory, ec) && !ec;
  if (!folder_opened)
    std::fprintf(stderr, "     原生文件夹控件=[%ls]，返回=[%s]\n", controls.c_str(),
                 selected_folder.c_str());
  check(folder_opened, "原生文件夹窗口返回选中的真实中文目录");
  fs::remove(directory, ec);

  const fs::path save_target = fs::current_path() / "build" / "agent" /
                               core::to_path("原生 保存.txt");
  fs::remove(save_target, ec);
  observed = false;
  title.clear();
  controls.clear();
  const std::string saved_path =
      drive_native_dialog(false, true, observed, title, save_target.wstring(), &controls);
  const bool save_selected = observed && !saved_path.empty() &&
                             core::to_path(saved_path).lexically_normal() ==
                                 save_target.lexically_normal();
  if (!save_selected)
    std::fprintf(stderr, "     原生保存控件=[%ls]，返回=[%s]\n", controls.c_str(),
                 saved_path.c_str());
  check(save_selected, "原生另存为窗口返回带中文和空格的目标路径");
  check(!fs::exists(save_target), "原生另存为仅返回路径而不擅自创建文件");
}

void test_encoding() {
  // GBK 的「中文」= D6 D0 CE C4
  const std::string gbk("\xD6\xD0\xCE\xC4", 4);
  const std::string utf8 = platform::iconv_to_utf8("GBK", gbk);
  std::printf("     GBK->UTF8 hex=");
  for (unsigned char c : utf8) std::printf("%02X", c);
  std::printf("\n");
  check(utf8 == "\xE4\xB8\xAD\xE6\x96\x87", "GBK 转 UTF-8 正确");
  check(platform::iconv_from_utf8("GBK", utf8) == gbk, "UTF-8 转回 GBK 正确");
  check(platform::iconv_to_utf8("UTF-8", "plain") == "plain", "UTF-8 直通");
}

}  // namespace

int main() {
  test_exec();
  test_process_stream();
  test_process_stdin();
  test_subprocess_lsp();
  test_subprocess_exit_state();
  test_subprocess_tree_kill();
  test_ascii_alias_dir();
  test_sync_file();
  test_long_path_list_and_remove();
  test_directory_watcher();
  test_conpty();
  test_ports();
  test_gdb_dap();
  test_file_replacement();
  test_drop_files();
  test_native_dialogs();
  test_encoding();
  std::printf("\n%s (%d failed)\n", g_failed == 0 ? "ALL PASS" : "FAILURES", g_failed);
  return g_failed == 0 ? 0 : 1;
}
