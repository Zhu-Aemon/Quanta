#include "platform/ports.h"

#include <winsock2.h>
// iphlpapi 必须在 winsock2 之后；顺序错了会撞旧版 winsock.h 的重定义。
#include <ws2tcpip.h>
#include <iphlpapi.h>
#include <tlhelp32.h>
#include <windows.h>

#include <algorithm>
#include <map>
#include <vector>

namespace platform {
namespace {

std::string narrow(const wchar_t* w) {
  if (w == nullptr || *w == L'\0') return {};
  const int n = ::WideCharToMultiByte(CP_UTF8, 0, w, -1, nullptr, 0, nullptr, nullptr);
  if (n <= 1) return {};
  std::string out(static_cast<size_t>(n - 1), '\0');
  ::WideCharToMultiByte(CP_UTF8, 0, w, -1, out.data(), n, nullptr, nullptr);
  return out;
}

/// 一次快照建 pid → 进程名 的表。逐个 pid 调 Snapshot 是 O(端口数 × 进程数)，
/// 60 个端口时实测 500ms，直接把界面卡死——所以必须只扫一次。
std::map<DWORD, std::string> process_names() {
  std::map<DWORD, std::string> names;
  HANDLE snap = ::CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
  if (snap == INVALID_HANDLE_VALUE) return names;
  PROCESSENTRY32W entry{};
  entry.dwSize = sizeof(entry);
  if (::Process32FirstW(snap, &entry)) {
    do {
      names.emplace(entry.th32ProcessID, narrow(entry.szExeFile));
    } while (::Process32NextW(snap, &entry));
  }
  ::CloseHandle(snap);
  return names;
}

std::string lookup_name(const std::map<DWORD, std::string>& names, DWORD pid) {
  const auto it = names.find(pid);
  return it == names.end() ? std::string() : it->second;
}

/// MIB 表里的地址本来就是网络字节序，直接交给 inet_ntop。
std::string address_v4(DWORD addr) {
  char buf[INET_ADDRSTRLEN] = {};
  if (::inet_ntop(AF_INET, &addr, buf, sizeof buf) != nullptr) return buf;
  return "0.0.0.0";
}

std::string address_v6(const UCHAR addr[16]) {
  char buf[INET6_ADDRSTRLEN] = {};
  if (::inet_ntop(AF_INET6, addr, buf, sizeof buf) != nullptr) return buf;
  return "::";
}

/// 先问一次长度再取表：两次调用之间表可能变长，失败就放弃这一轮（下一轮 tick 会重试）。
template <typename Table, typename Fetch>
bool fetch_table(Fetch fetch, std::vector<unsigned char>& storage, const Table*& out) {
  DWORD size = 0;
  if (fetch(nullptr, &size) != ERROR_INSUFFICIENT_BUFFER || size == 0) return false;
  storage.assign(size, 0);
  if (fetch(storage.data(), &size) != NO_ERROR) return false;
  out = reinterpret_cast<const Table*>(storage.data());
  return true;
}

}  // namespace

std::vector<core::PortInfo> list_listen_ports() {
  std::vector<core::PortInfo> out;
  WSADATA wsa{};
  const bool started = ::WSAStartup(MAKEWORD(2, 2), &wsa) == 0;

  // 进程名只扫一次快照；逐个 pid 各扫一遍是 O(端口数 × 进程数)，实测 500ms
  const std::map<DWORD, std::string> names = process_names();
  std::vector<unsigned char> storage;
  {
    const MIB_TCPTABLE_OWNER_PID* table = nullptr;
    const auto fetch = [](void* buf, DWORD* size) {
      return ::GetExtendedTcpTable(buf, size, FALSE, AF_INET, TCP_TABLE_OWNER_PID_LISTENER, 0);
    };
    if (fetch_table(fetch, storage, table)) {
      for (DWORD i = 0; i < table->dwNumEntries; ++i) {
        const MIB_TCPROW_OWNER_PID& row = table->table[i];
        if (row.dwState != MIB_TCP_STATE_LISTEN) continue;
        core::PortInfo info;
        info.port = static_cast<int>(ntohs(static_cast<u_short>(row.dwLocalPort)));
        info.address = address_v4(row.dwLocalAddr);
        info.pid = static_cast<int>(row.dwOwningPid);
        info.process = lookup_name(names, row.dwOwningPid);
        out.push_back(std::move(info));
      }
    }
  }
  {
    const MIB_TCP6TABLE_OWNER_PID* table = nullptr;
    const auto fetch = [](void* buf, DWORD* size) {
      return ::GetExtendedTcpTable(buf, size, FALSE, AF_INET6, TCP_TABLE_OWNER_PID_LISTENER, 0);
    };
    if (fetch_table(fetch, storage, table)) {
      for (DWORD i = 0; i < table->dwNumEntries; ++i) {
        const MIB_TCP6ROW_OWNER_PID& row = table->table[i];
        if (row.dwState != MIB_TCP_STATE_LISTEN) continue;
        core::PortInfo info;
        info.port = static_cast<int>(ntohs(static_cast<u_short>(row.dwLocalPort)));
        info.address = address_v6(row.ucLocalAddr);
        info.pid = static_cast<int>(row.dwOwningPid);
        info.process = lookup_name(names, row.dwOwningPid);
        out.push_back(std::move(info));
      }
    }
  }

  if (started) ::WSACleanup();
  std::sort(out.begin(), out.end(),
            [](const core::PortInfo& a, const core::PortInfo& b) { return a.port < b.port; });
  out.erase(std::unique(out.begin(), out.end(),
                        [](const core::PortInfo& a, const core::PortInfo& b) {
                          return a.port == b.port && a.pid == b.pid;
                        }),
            out.end());
  return out;
}

}  // namespace platform
