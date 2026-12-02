#pragma once

#include <string>

namespace ui {

/// 跑外部命令（编译器、解释器）。UI 层只认这个接口，
/// posix/win32 各自实现 fork/exec 或 CreateProcess。
class ProcessHost {
 public:
  virtual ~ProcessHost() = default;

  /// 用系统 shell 解释命令；stdout/stderr 合并成一条输出流。
  virtual void start(const std::string& command) = 0;
  virtual bool running() const = 0;
  /// 取走上次 poll 之后新到的输出。
  virtual std::string take_output() = 0;
  /// -1 表示还在跑；>= 0 是退出码（调用后 running() 变 false）。
  virtual int poll() = 0;
  virtual void kill() = 0;
  /// 供事件循环 select/poll 用的读端 fd，没有进程时返回 -1。
  virtual int fd() const = 0;
  /// 往子进程 stdin 写数据（交互式 REPL 用）。
  virtual void write(std::string_view data) = 0;
};

}  // namespace ui
