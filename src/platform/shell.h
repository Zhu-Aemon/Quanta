#pragma once

#include <memory>
#include <string>
#include <string_view>

namespace platform {

/// 交互式终端后端抽象：本地为 forkpty / ConPTY（Shell），远端为经 SSH 通道转发的 RemoteShell。
class IShell {
 public:
  virtual ~IShell() = default;
  virtual bool start(const std::string& dir) = 0;
  virtual bool start(const std::string& dir, int cols, int rows) = 0;
  /// 直接在 PTY 中执行指定命令（不经过交互式 shell 回显与提示符）；为空时等同于 start(dir, cols, rows)。
  virtual bool start(const std::string& dir, int cols, int rows, const std::string& command) {
    if (command.empty()) return start(dir, cols, rows);
    if (!start(dir, cols, rows)) return false;
    write(command + "\n");
    return true;
  }
  /// 启动交互式终端并按当前 shell 语法原生激活虚拟环境（如 nushell `overlay use` / bash `source`）。
  virtual bool start_with_venv(const std::string& dir, int cols, int rows,
                               const std::string& venv_dir) {
    (void)venv_dir;
    return start(dir, cols, rows);
  }
  virtual void stop() = 0;
  virtual bool running() const = 0;
  virtual int fd() const = 0;
  virtual bool has_output() const = 0;
  virtual std::string read(int max = 65536) = 0;
  virtual void write(std::string_view s) = 0;
  virtual void resize(int cols, int rows) = 0;
};

/// 用 forkpty / ConPTY 起的交互式 shell：非阻塞读写，写入直接进终端。
class Shell final : public IShell {
 public:
  Shell();
  Shell(const Shell&) = delete;
  Shell& operator=(const Shell&) = delete;
  ~Shell() override;

  bool start(const std::string& dir) override;
  bool start(const std::string& dir, int cols, int rows) override;
  bool start(const std::string& dir, int cols, int rows, const std::string& command) override;
  bool start_with_venv(const std::string& dir, int cols, int rows,
                       const std::string& venv_dir) override;
  void stop() override;
  bool running() const override;
  /// POSIX 是可 poll 的 fd；Windows 没有 fd 概念，返回 -1。
  int fd() const override;
  /// 此刻有没有可读输出。事件循环用它决定要不要调 read()。
  bool has_output() const override;

  /// 读当前可读的输出；没有数据时返回空串。
  std::string read(int max = 65536) override;
  void write(std::string_view s) override;
  void resize(int cols, int rows) override;

  struct State;  // 各平台的实现细节（句柄/fd），定义在对应的 .cpp 里

 private:
  bool start_impl(const std::string& dir, int cols, int rows, const std::string& command,
                  const std::string& venv_dir);
  std::unique_ptr<State> state_;
};

}  // namespace platform
