#pragma once

#include <memory>
#include <string>
#include <string_view>

#include "core/lsp_transport.h"

namespace platform {

/// DAP attach 用的 TCP 传输：直接连 debugpy.listen 暴露的 DAP 端口。
/// start() 不使用；由 connect(host, port) 建立连接。
class TcpTransport : public core::LspTransport {
 public:
  TcpTransport();
  ~TcpTransport() override;
  TcpTransport(const TcpTransport&) = delete;
  TcpTransport& operator=(const TcpTransport&) = delete;

  bool start(const std::string& command, const std::string& cwd) override;
  bool connect(const std::string& host, int port) override;
  void write(std::string_view data) override;
  std::string read_available() override;
  int fd() const override;
  bool alive() const override;
  void stop() override;

  struct State;

 private:
  std::unique_ptr<State> state_;
};

}  // namespace platform
