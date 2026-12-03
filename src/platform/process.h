#pragma once

#include <memory>
#include <string>
#include <string_view>

#include "ui/process_host.h"

namespace platform {

/// 跑外部命令（编译器、解释器）的宿主：fork/exec 或 CreateProcess，各平台自己实现。
/// stdout 与 stderr 合并成一条流，非阻塞读。
class ProcessHost : public ui::ProcessHost {
 public:
  ProcessHost();
  ~ProcessHost() override;
  ProcessHost(const ProcessHost&) = delete;
  ProcessHost& operator=(const ProcessHost&) = delete;

  void start(const std::string& command) override;
  bool running() const override;
  std::string take_output() override;
  int poll() override;
  void kill() override;
  /// 只有 POSIX 有可 poll 的 fd；Windows 返回 -1，靠 has_output() 轮询。
  int fd() const override;
  void write(std::string_view data) override;

  /// 管道里此刻有没有可读字节。事件循环用它决定要不要调 take_output()。
  bool has_output() const;

  struct State;  // 各平台的实现细节（句柄/fd），定义在对应的 .cpp 里

 private:
  std::unique_ptr<State> state_;
};

}  // namespace platform
