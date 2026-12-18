#pragma once

#include <functional>
#include <map>
#include <set>
#include <string>
#include <vector>

#include "core/lsp_transport.h"

namespace core {

/// Jedi 补全候选：label/insert 都是完整标识符（编辑器删除当前前缀后插入）。
struct PythonCompletion {
  std::string label;
  std::string insert_text;
  std::string detail;
};

/// 用项目解释器的 Jedi 做补全的常驻辅助进程（JSON 行协议）。
/// 不依赖 pylsp 插件是否健康；进程启动失败时 running() 为 false，调用方可回退 pylsp。
class PythonCompleter {
 public:
  void attach(LspTransport* transport) { transport_ = transport; }
  /// 远端 Linux 的辅助进程命令必须按 POSIX sh 语法引用（Windows 客户端也一样）。
  void set_remote_mode(bool remote) { remote_ = remote; }
  /// 启动或复用指定解释器/目录的辅助进程；命令变化或进程退出会重启。
  bool start(const std::string& python_command, const std::string& cwd);
  void stop();
  bool running() const;
  bool unavailable() const { return fatal_; }
  void pump();
  /// 发送补全请求（row/col 为 0 起：row 行、该行 UTF-8 码点偏移），返回请求 id；未运行返回 -1。
  int complete(const std::string& code, const std::string& path, int row, int col);
  int fd() const;

  std::function<void(int id, std::vector<PythonCompletion> items)> on_completion;
  std::function<void()> on_change;
  std::function<void(const std::string&)> on_log;

 private:
  void handle_line(const std::string& line);
  LspTransport* transport_ = nullptr;
  bool remote_ = false;
  std::string command_;
  std::string cwd_;
  std::string buffer_;
  int next_id_ = 1;
  bool fatal_ = false;
  double last_fail_ms_ = -1e9;
  std::set<int> pending_;
};

/// 内嵌的 Python 辅助脚本（纯 Jedi + stdlib，可独立运行）。
const char* python_complete_helper_script();

}  // namespace core
