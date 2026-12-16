#pragma once

#include <string>
#include <string_view>

namespace core {

/// LSP 要双向通信：父进程写 stdin、读 stdout。平台各自实现。
class LspTransport {
 public:
  virtual ~LspTransport() = default;

  virtual bool start(const std::string& command, const std::string& cwd) = 0;
  /// 只对 TCP 传输有效（DAP attach）；普通子进程传输返回 false。
  virtual bool connect(const std::string& host, int port) {
    (void)host;
    (void)port;
    return false;
  }
  virtual void write(std::string_view data) = 0;
  /// 非阻塞：读走当前可读的全部字节（没有就返回空串）。
  virtual std::string read_available() = 0;
  /// 供事件循环 poll 的读端 fd，进程结束返回 -1。
  virtual int fd() const = 0;
  /// 真正由本进程启动的子进程通道（区别于测试中的 ScriptedTransport）。
  virtual bool is_process() const { return false; }
  virtual bool alive() const = 0;
  virtual void stop() = 0;
};

}  // namespace core
