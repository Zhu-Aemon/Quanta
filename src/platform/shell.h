#pragma once

#include <memory>
#include <string>
#include <string_view>

namespace platform {

/// 用 forkpty / ConPTY 起的交互式 shell：非阻塞读写，写入直接进终端。
class Shell {
 public:
  Shell();
  Shell(const Shell&) = delete;
  Shell& operator=(const Shell&) = delete;
  ~Shell();

  bool start(const std::string& dir);
  bool start(const std::string& dir, int cols, int rows);
  void stop();
  bool running() const;
  /// POSIX 是可 poll 的 fd；Windows 没有 fd 概念，返回 -1。
  int fd() const;
  /// 此刻有没有可读输出。事件循环用它决定要不要调 read()。
  bool has_output() const;

  /// 读当前可读的输出；没有数据时返回空串。
  std::string read(int max = 65536);
  void write(std::string_view s);
  void resize(int cols, int rows);

  struct State;  // 各平台的实现细节（句柄/fd），定义在对应的 .cpp 里

 private:
  std::unique_ptr<State> state_;
};

}  // namespace platform
