#pragma once

#include <memory>
#include <string>
#include <string_view>

#include "core/lsp_transport.h"

namespace platform {

/// LSP/DAP 语言服务器的传输层：父写子进程 stdin、读子进程 stdout。
class Subprocess : public core::LspTransport {
 public:
  Subprocess();
  ~Subprocess() override;
  Subprocess(const Subprocess&) = delete;
  Subprocess& operator=(const Subprocess&) = delete;

  bool start(const std::string& command, const std::string& cwd) override;
  void write(std::string_view data) override;
  std::string read_available() override;
  /// POSIX 是可 poll 的 fd；Windows 返回 -1（用 has_output 轮询）。
  int fd() const override;
  bool is_process() const override { return true; }
  bool alive() const override;
  void stop() override;

  /// 此刻有没有可读字节。两个平台的事件循环都用它。
  bool has_output() const;

  struct State;  // 各平台的实现细节（句柄/fd），定义在对应的 .cpp 里

 private:
  std::unique_ptr<State> state_;
};

}  // namespace platform
