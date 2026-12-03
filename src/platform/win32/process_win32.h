#pragma once

#include <string>
#include <string_view>

#include "ui/process_host.h"

namespace platform {

/// CreateProcess + 匿名管道，stdout/stderr 合并成一条流。
/// 接口语义与 posix 版一致：非阻塞读、fd() 是_peek 出来还有没有数据用的探针，
/// 所以这里给一个"每次 poll 前先 PeekNamedPipe"的 fd 抽象——见 has_output()。
class ProcessPosix : public ui::ProcessHost {
 public:
  ProcessPosix() = default;
  ~ProcessPosix() override;
  ProcessPosix(const ProcessPosix&) = delete;
  ProcessPosix& operator=(const ProcessPosix&) = delete;

  void start(const std::string& command) override;
  bool running() const override { return process_ != nullptr; }
  std::string take_output() override;
  int poll() override;
  void kill() override;
  /// 没有 fd 概念（Windows 事件循环用 has_output()），返回 -1 让通用代码走轮询。
  int fd() const override { return -1; }
  void write(std::string_view data) override;

  /// 管道里此刻有没有可读字节（事件循环用）。
  bool has_output() const;

 private:
  void close_all();

  void* process_ = nullptr;  // HANDLE
  void* thread_ = nullptr;   // HANDLE
  void* out_read_ = nullptr;
  void* out_write_ = nullptr;
  void* in_read_ = nullptr;
  void* in_write_ = nullptr;
  int exit_code_ = -1;
  bool exited_ = false;
};

}  // namespace platform
