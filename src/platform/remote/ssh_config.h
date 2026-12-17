#pragma once

#include <string>
#include <vector>

namespace platform {

struct SshHostEntry {
  std::string alias;
  std::string hostname;
  std::string user;
  std::string port;
};

/// 读取本机 ~/.ssh/config 里的 Host 别名列表，供命令面板快速补全。
/// 实际连接仍交给真正的 OpenSSH 客户端执行，完整保留 Match / Include / ProxyJump 等高级语法。
std::vector<SshHostEntry> parse_ssh_config_hosts();

}  // namespace platform
