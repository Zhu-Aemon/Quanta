#pragma once

#include <string>
#include <string_view>

#include "ui/process_host.h"

namespace platform {

class ProcessPosix : public ui::ProcessHost {
 public:
  ProcessPosix() = default;
  ~ProcessPosix() override;
  ProcessPosix(const ProcessPosix&) = delete;
  ProcessPosix& operator=(const ProcessPosix&) = delete;

  void start(const std::string& command) override;
  bool running() const override { return pid_ > 0; }
  std::string take_output() override;
  int poll() override;
  void kill() override;
  int fd() const override { return pipe_[0]; }
  void write(std::string_view data) override;

 private:
  void close_pipe();

  int pid_ = -1;
  int pipe_[2] = {-1, -1};
  int in_[2] = {-1, -1};  // 父写 in_[1]，子读 in_[0]
  int exit_code_ = -1;
  bool exited_ = false;
  std::string out_;
};

}  // namespace platform
