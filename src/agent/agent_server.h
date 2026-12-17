#pragma once

namespace agent {

/// 运行远端代理主循环：从 in_fd 读入 RemoteMux 帧，向 out_fd 写回响应与异步流。
/// 所有诊断日志只写 stderr，绝不污染 out_fd 的二进制帧通道。
int run_agent_loop(int in_fd, int out_fd);

}  // namespace agent
