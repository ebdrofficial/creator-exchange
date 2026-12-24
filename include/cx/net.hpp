// Small RAII helpers over POSIX sockets.
#pragma once

#include <arpa/inet.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <sys/socket.h>
#include <unistd.h>

#include <cerrno>
#include <cstdint>
#include <stdexcept>
#include <string>
#include <system_error>
#include <utility>

namespace cx {

class Fd {
 public:
  Fd() = default;
  explicit Fd(int fd) : fd_(fd) {}
  ~Fd() {
    if (fd_ >= 0) ::close(fd_);
  }
  Fd(Fd&& o) noexcept : fd_(std::exchange(o.fd_, -1)) {}
  Fd& operator=(Fd&& o) noexcept {
    std::swap(fd_, o.fd_);
    return *this;
  }
  int get() const { return fd_; }

 private:
  int fd_ = -1;
};

struct Endpoint {
  std::string host = "127.0.0.1";
  std::uint16_t port = 0;
};

inline int check(int result, const char* what) {
  if (result < 0) throw std::system_error(errno, std::generic_category(), what);
  return result;
}

inline sockaddr_in to_sockaddr(const Endpoint& e) {
  sockaddr_in a{};
  a.sin_family = AF_INET;
  a.sin_port = htons(e.port);
  if (::inet_pton(AF_INET, e.host.c_str(), &a.sin_addr) != 1) {
    throw std::invalid_argument("not an IPv4 address: " + e.host);
  }
  return a;
}

inline const sockaddr* generic(const sockaddr_in& a) {
  return reinterpret_cast<const sockaddr*>(&a);
}

inline Fd open_socket(int type) {
  return Fd(check(::socket(AF_INET, type | SOCK_CLOEXEC, 0), "socket"));
}

inline void set_option(const Fd& fd, int level, int name, int value) {
  check(::setsockopt(fd.get(), level, name, &value, sizeof value), "setsockopt");
}

inline void bind_to(const Fd& fd, const Endpoint& e) {
  const sockaddr_in a = to_sockaddr(e);
  check(::bind(fd.get(), generic(a), sizeof a), "bind");
}

inline std::uint16_t local_port(const Fd& fd) {
  sockaddr_in a{};
  socklen_t n = sizeof a;
  check(::getsockname(fd.get(), reinterpret_cast<sockaddr*>(&a), &n), "getsockname");
  return ntohs(a.sin_port);
}

inline bool is_multicast(const Endpoint& e) {
  return IN_MULTICAST(ntohl(to_sockaddr(e).sin_addr.s_addr));
}

inline bool would_block() { return errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR; }

}  // namespace cx
