#include "platform/tcp.h"

#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>

#include <algorithm>
#include <cstring>

namespace platform {
namespace {

bool ensure_winsock() {
  static const bool ready = [] {
    WSADATA data{};
    return WSAStartup(MAKEWORD(2, 2), &data) == 0;
  }();
  return ready;
}

}  // namespace

struct TcpTransport::State {
  SOCKET sock = INVALID_SOCKET;
  bool alive = false;
};

TcpTransport::TcpTransport() : state_(std::make_unique<State>()) {}
TcpTransport::~TcpTransport() { stop(); }

bool TcpTransport::start(const std::string&, const std::string&) { return false; }

bool TcpTransport::connect(const std::string& host, int port) {
  stop();
  if (port <= 0 || port > 65535 || !ensure_winsock()) return false;
  addrinfo hints{};
  hints.ai_family = AF_UNSPEC;
  hints.ai_socktype = SOCK_STREAM;
  addrinfo* resolved = nullptr;
  const std::string service = std::to_string(port);
  if (getaddrinfo(host.c_str(), service.c_str(), &hints, &resolved) != 0) return false;
  bool connected = false;
  for (addrinfo* it = resolved; it && !connected; it = it->ai_next) {
    SOCKET sock = ::socket(it->ai_family, it->ai_socktype, it->ai_protocol);
    if (sock == INVALID_SOCKET) continue;
    u_long nonblocking = 1;
    ioctlsocket(sock, FIONBIO, &nonblocking);
    const int rc = ::connect(sock, it->ai_addr, static_cast<int>(it->ai_addrlen));
    if (rc == SOCKET_ERROR && WSAGetLastError() != WSAEWOULDBLOCK) {
      closesocket(sock);
      continue;
    }
    fd_set writable;
    FD_ZERO(&writable);
    FD_SET(sock, &writable);
    fd_set errors;
    FD_ZERO(&errors);
    FD_SET(sock, &errors);
    timeval timeout{3, 0};
    const int ready = select(0, nullptr, &writable, &errors, &timeout);
    int so_error = 0;
    int length = sizeof(so_error);
    if (ready > 0 && !FD_ISSET(sock, &errors) &&
        getsockopt(sock, SOL_SOCKET, SO_ERROR, reinterpret_cast<char*>(&so_error), &length) == 0 &&
        so_error == 0) {
      state_->sock = sock;
      state_->alive = true;
      connected = true;
    } else {
      closesocket(sock);
    }
  }
  freeaddrinfo(resolved);
  return connected;
}

void TcpTransport::write(std::string_view data) {
  if (!state_->alive) return;
  size_t sent = 0;
  while (sent < data.size()) {
    const int n = ::send(state_->sock, data.data() + sent, static_cast<int>(data.size() - sent), 0);
    if (n > 0) {
      sent += static_cast<size_t>(n);
      continue;
    }
    if (n == SOCKET_ERROR && WSAGetLastError() == WSAEWOULDBLOCK) {
      Sleep(1);
      continue;
    }
    state_->alive = false;
    return;
  }
}

std::string TcpTransport::read_available() {
  if (!state_->alive) return {};
  std::string out;
  char buffer[65536];
  for (;;) {
    const int n = ::recv(state_->sock, buffer, static_cast<int>(sizeof(buffer)), 0);
    if (n > 0) {
      out.append(buffer, static_cast<size_t>(n));
      continue;
    }
    if (n == 0) {
      state_->alive = false;
      break;
    }
    if (WSAGetLastError() == WSAEWOULDBLOCK) break;
    state_->alive = false;
    break;
  }
  return out;
}

int TcpTransport::fd() const { return -1; }

bool TcpTransport::alive() const { return state_->alive; }

void TcpTransport::stop() {
  if (state_->sock != INVALID_SOCKET) {
    closesocket(state_->sock);
    state_->sock = INVALID_SOCKET;
  }
  state_->alive = false;
}

}  // namespace platform
