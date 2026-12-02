#pragma once

#include <string>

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

 private:
  void close_pipe();

  int pid_ = -1;
  int pipe_[2] = {-1, -1};
  int exit_code_ = -1;
  bool exited_ = false;
  std::string out_;
};

}  // namespace platform
