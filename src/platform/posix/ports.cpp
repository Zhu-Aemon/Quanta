#include "platform/ports.h"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <map>
#include <sstream>

#if defined(__linux__)
#include <dirent.h>
#include <unistd.h>
#endif

namespace platform {
namespace {

#if defined(__linux__)

/// /proc/net/tcp 的 local_address 是「按字节倒序的十六进制 IP:端口」，这里还原成点分地址。
std::string decode_address(const std::string& hex_ip) {
  if (hex_ip.size() == 32) return hex_ip == std::string(32, '0') ? "::" : "[IPv6]";
  if (hex_ip.size() != 8) return hex_ip;
  unsigned long v = std::strtoul(hex_ip.c_str(), nullptr, 16);
  char buf[32];
  std::snprintf(buf, sizeof(buf), "%lu.%lu.%lu.%lu", v & 0xFF, (v >> 8) & 0xFF, (v >> 16) & 0xFF,
                (v >> 24) & 0xFF);
  return buf;
}

std::string read_comm(int pid) {
  std::ifstream in("/proc/" + std::to_string(pid) + "/comm");
  std::string name;
  if (!in) return name;
  std::getline(in, name);
  if (!name.empty() && name.back() == '\n') name.pop_back();
  return name;
}

/// socket inode → 进程号：扫 /proc/*/fd 找指向 socket:[inode] 的符号链接。
std::map<unsigned long, int> socket_owners() {
  std::map<unsigned long, int> owners;
  DIR* proc = opendir("/proc");
  if (!proc) return owners;
  while (dirent* ent = readdir(proc)) {
    char* end = nullptr;
    const long pid = std::strtol(ent->d_name, &end, 10);
    if (pid <= 0 || (end && *end != '\0')) continue;
    const std::string fd_dir = "/proc/" + std::string(ent->d_name) + "/fd";
    DIR* fds = opendir(fd_dir.c_str());
    if (!fds) continue;
    while (dirent* fd = readdir(fds)) {
      if (fd->d_name[0] == '.') continue;
      char link[64];
      const ssize_t n = readlink((fd_dir + "/" + fd->d_name).c_str(), link, sizeof(link) - 1);
      if (n <= 0) continue;
      link[n] = '\0';
      unsigned long inode = 0;
      if (std::sscanf(link, "socket:[%lu]", &inode) == 1 && inode > 0) owners[inode] = static_cast<int>(pid);
    }
    closedir(fds);
  }
  closedir(proc);
  return owners;
}

void collect(const char* file, const std::map<unsigned long, int>& owners, std::vector<core::PortInfo>& out) {
  std::ifstream in(file);
  if (!in) return;
  std::string line;
  std::getline(in, line);  // 表头
  while (std::getline(in, line)) {
    std::istringstream iss(line);
    std::string sl, local, remote, state;
    if (!(iss >> sl >> local >> remote >> state)) continue;
    if (state != "0A") continue;  // 只留 LISTEN
    const size_t colon = local.rfind(':');
    if (colon == std::string::npos) continue;
    core::PortInfo info;
    const std::string ip_hex = local.substr(0, colon);
    info.port = static_cast<int>(std::strtol(local.substr(colon + 1).c_str(), nullptr, 16));
    info.address = decode_address(ip_hex);
    // 后面的字段：tx:rx tr:tm->when retrnsmt uid timeout inode
    std::string txrx, trtm, retrnsmt, uid, timeout, inode;
    if (iss >> txrx >> trtm >> retrnsmt >> uid >> timeout >> inode) {
      const unsigned long ino = std::strtoul(inode.c_str(), nullptr, 10);
      const auto it = owners.find(ino);
      if (it != owners.end()) {
        info.pid = it->second;
        info.process = read_comm(info.pid);
      }
    }
    out.push_back(std::move(info));
  }
}

#endif  // __linux__

}  // namespace

std::vector<core::PortInfo> list_listen_ports() {
  std::vector<core::PortInfo> out;
#if defined(__linux__)
  const std::map<unsigned long, int> owners = socket_owners();
  collect("/proc/net/tcp", owners, out);
  collect("/proc/net/tcp6", owners, out);
  std::sort(out.begin(), out.end(), [](const core::PortInfo& a, const core::PortInfo& b) { return a.port < b.port; });
  out.erase(std::unique(out.begin(), out.end(),
                        [](const core::PortInfo& a, const core::PortInfo& b) { return a.port == b.port && a.pid == b.pid; }),
            out.end());
#endif
  return out;
}

}  // namespace platform
