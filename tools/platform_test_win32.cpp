// 平台层自测：进程管道 / ConPTY / 端口 / 编码转换 / 同步 exec。
// 这些是不依赖窗口的部分，可以在没有交互桌面的会话里跑。
#include <cstdio>
#include <string>
#include <thread>
#include <chrono>

#include "core/shell.h"
#include "platform/encoding.h"
#include "platform/exec.h"
#include "platform/ports.h"
#include "platform/process.h"
#include "platform/shell.h"
#include "platform/subprocess.h"

namespace {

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
  // 终端至少要把我们敲的命令回显出来，并且有 ANSI/CRLF 处理的空间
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
  test_conpty();
  test_ports();
  test_encoding();
  std::printf("\n%s (%d failed)\n", g_failed == 0 ? "ALL PASS" : "FAILURES", g_failed);
  return g_failed == 0 ? 0 : 1;
}
