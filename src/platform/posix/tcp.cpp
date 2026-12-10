#include "platform/tcp.h"

#include <arpa/inet.h>
#include <fcntl.h>
#include <netdb.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>

#include <cerrno>
#include <cstring>
#include <string>

namespace platform {

struct TcpTransport::State {
  int fd = -1;
  bool alive = false;
};

TcpTransport::TcpTransport() : state_(std::make_unique<State>()) {}
TcpTransport::~TcpTransport() { stop(); }

bool TcpTransport::start(const std::string&, const std::string&) { return false; }

bool TcpTransport::connect(const std::string& host, int port) {
  stop();
  if (port <= 0 || port > 65535) return false;
  addrinfo hints{};
  hints.ai_family = AF_UNSPEC;
  hints.ai_socktype = SOCK_STREAM;
  addrinfo* resolved = nullptr;
  const std::string service = std::to_string(port);
  if (getaddrinfo(host.c_str(), service.c_str(), &hints, &resolved) != 0) return false;
  bool connected = false;
  for (addrinfo* it = resolved; it && !connected; it = it->ai_next) {
    const int fd = ::socket(it->ai_family, it->ai_socktype, it->ai_protocol);
    if (fd < 0) continue;
    const int flags = fcntl(fd, F_GETFL, 0);
    if (flags >= 0) fcntl(fd, F_SETFL, flags | O_NONBLOCK);
    int rc = ::connect(fd, it->ai_addr, it->ai_addrlen);
    if (rc < 0 && errno == EINPROGRESS) {
      pollfd entry{fd, POLLOUT, 0};
      rc = poll(&entry, 1, 3000);
      if (rc > 0) {
        int so_error = 0;
        socklen_t length = sizeof(so_error);
        if (getsockopt(fd, SOL_SOCKET, SO_ERROR, &so_error, &length) == 0 && so_error == 0)
          rc = 0;
        else
          rc = -1;
      } else {
        rc = -1;
      }
    }
    if (rc == 0) {
      state_->fd = fd;
      state_->alive = true;
      connected = true;
    } else {
      ::close(fd);
    }
  }
  freeaddrinfo(resolved);
  return connected;
}

void TcpTransport::write(std::string_view data) {
  if (!state_->alive) return;
  size_t sent = 0;
  while (sent < data.size()) {
    const ssize_t n = ::send(state_->fd, data.data() + sent, data.size() - sent, 0);
    if (n > 0) {
      sent += static_cast<size_t>(n);
      continue;
    }
    if (n < 0 && (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK)) {
      pollfd entry{state_->fd, POLLOUT, 0};
      if (poll(&entry, 1, 200) > 0) continue;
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
    const ssize_t n = ::recv(state_->fd, buffer, sizeof(buffer), 0);
    if (n > 0) {
      out.append(buffer, static_cast<size_t>(n));
      continue;
    }
    if (n == 0) {
      state_->alive = false;
      break;
    }
    if (errno == EINTR) continue;
    if (errno == EAGAIN || errno == EWOULDBLOCK) break;
    state_->alive = false;
    break;
  }
  return out;
}

int TcpTransport::fd() const { return state_->fd; }

bool TcpTransport::alive() const { return state_->alive; }

void TcpTransport::stop() {
  if (state_->fd >= 0) {
    ::close(state_->fd);
    state_->fd = -1;
  }
  state_->alive = false;
}

}  // namespace platform
