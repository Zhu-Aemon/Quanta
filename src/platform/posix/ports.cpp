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
#elif defined(__APPLE__)
#include <arpa/inet.h>
#include <libproc.h>
#include <sys/proc_info.h>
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

#if defined(__APPLE__)
void collect_apple_ports(std::vector<core::PortInfo>& out) {
  int bytes = proc_listallpids(nullptr, 0);
  if (bytes <= 0) return;
  std::vector<pid_t> pids(static_cast<size_t>(bytes) / sizeof(pid_t) + 64, 0);
  const int count = proc_listallpids(pids.data(), static_cast<int>(pids.size() * sizeof(pid_t)));
  if (count <= 0) return;

  for (int i = 0; i < count; ++i) {
    const pid_t pid = pids[static_cast<size_t>(i)];
    if (pid <= 0) continue;
    const int fd_bytes = proc_pidinfo(pid, PROC_PIDLISTFDS, 0, nullptr, 0);
    if (fd_bytes <= 0) continue;
    std::vector<proc_fdinfo> fds(static_cast<size_t>(fd_bytes) / sizeof(proc_fdinfo));
    const int got = proc_pidinfo(pid, PROC_PIDLISTFDS, 0, fds.data(),
                                 static_cast<int>(fds.size() * sizeof(proc_fdinfo)));
    if (got <= 0) continue;
    const int n_fds = got / static_cast<int>(sizeof(proc_fdinfo));

    char proc_title[PROC_PIDPATHINFO_MAXSIZE] = {};
    if (proc_name(pid, proc_title, sizeof(proc_title)) <= 0) proc_title[0] = '\0';

    for (int j = 0; j < n_fds; ++j) {
      if (fds[static_cast<size_t>(j)].proc_fdtype != PROX_FDTYPE_SOCKET) continue;
      socket_fdinfo si{};
      if (proc_pidfdinfo(pid, fds[static_cast<size_t>(j)].proc_fd, PROC_PIDFDSOCKETINFO, &si,
                         sizeof(si)) != sizeof(si)) {
        continue;
      }
      if (si.psi.soi_kind != SOCKINFO_TCP) continue;
      if (si.psi.soi_proto.pri_tcp.tcpsi_state != TSI_S_LISTEN) continue;
      const in_socket_info& ini = si.psi.soi_proto.pri_tcp.tcpsi_ini;
      const int port = static_cast<int>(ntohs(static_cast<uint16_t>(ini.insi_lport)));
      if (port <= 0) continue;
      char addr[INET6_ADDRSTRLEN] = {};
      if (si.psi.soi_family == AF_INET) {
        ::inet_ntop(AF_INET, &ini.insi_laddr.ina_46.i46a_addr4, addr, sizeof(addr));
      } else if (si.psi.soi_family == AF_INET6) {
        ::inet_ntop(AF_INET6, &ini.insi_laddr.ina_6, addr, sizeof(addr));
      }
      core::PortInfo info;
      info.port = port;
      info.pid = static_cast<int>(pid);
      info.address = addr[0] ? std::string(addr) : "127.0.0.1";
      info.process = proc_title[0] ? std::string(proc_title) : "?";
      out.push_back(std::move(info));
    }
  }
}
#endif  // __APPLE__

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
#elif defined(__APPLE__)
  collect_apple_ports(out);
  std::sort(out.begin(), out.end(), [](const core::PortInfo& a, const core::PortInfo& b) { return a.port < b.port; });
  out.erase(std::unique(out.begin(), out.end(),
                        [](const core::PortInfo& a, const core::PortInfo& b) { return a.port == b.port && a.pid == b.pid; }),
            out.end());
#endif
  return out;
}

}  // namespace platform
