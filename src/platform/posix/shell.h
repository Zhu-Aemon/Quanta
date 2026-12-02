#pragma once

#include <string>
#include <string_view>

namespace platform {

/// 用 forkpty 起的交互式 shell：非阻塞读，写入直接进终端。
class Shell {
 public:
  Shell() = default;
  Shell(const Shell&) = delete;
  Shell& operator=(const Shell&) = delete;
  ~Shell();

  bool start(const std::string& dir);
  void stop();
  bool running() const { return fd_ >= 0; }
  int fd() const { return fd_; }

  /// 读当前可读的输出；没有数据时返回空串。
  std::string read(int max = 65536);
  void write(std::string_view s);
  void resize(int cols, int rows);

 private:
  int fd_ = -1;
  int pid_ = -1;
};

}  // namespace platform
