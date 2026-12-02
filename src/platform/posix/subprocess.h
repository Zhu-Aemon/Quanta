#pragma once

#include <string>
#include <string_view>

#include "core/lsp_transport.h"

namespace platform {

class Subprocess : public core::LspTransport {
 public:
  Subprocess() = default;
  ~Subprocess() override;
  Subprocess(const Subprocess&) = delete;
  Subprocess& operator=(const Subprocess&) = delete;

  bool start(const std::string& command, const std::string& cwd) override;
  void write(std::string_view data) override;
  std::string read_available() override;
  int fd() const override { return out_[0]; }
  bool alive() const override { return pid_ > 0; }
  void stop() override;

 private:
  void close_all();
  int in_[2] = {-1, -1};   // 父写 in_[1]，子读 in_[0]
  int out_[2] = {-1, -1};  // 子写 out_[1]，父读 out_[0]
  int pid_ = -1;
};

}  // namespace platform
