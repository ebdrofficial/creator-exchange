// A minimal order-entry client.
#pragma once

#include <poll.h>

#include <chrono>
#include <cstring>
#include <optional>
#include <vector>

#include "cx/net.hpp"
#include "cx/wire.hpp"

namespace cx {

class Client {
 public:
  Client(const Endpoint& server, ParticipantId participant) : fd_(open_socket(SOCK_STREAM)) {
    const sockaddr_in a = to_sockaddr(server);
    check(::connect(fd_.get(), generic(a), sizeof a), "connect");
    set_option(fd_, IPPROTO_TCP, TCP_NODELAY, 1);
    wire::Request login;
    login.type = wire::RequestType::Login;
    login.participant = participant;
    send(login);
  }

  void send(const wire::Request& r) { send_bytes(&r, sizeof r); }

  void send_bytes(const void* data, std::size_t n) {
    const char* p = static_cast<const char*>(data);
    while (n > 0) {
      const ssize_t k = ::send(fd_.get(), p, n, MSG_NOSIGNAL);
      if (k < 0 && errno == EINTR) continue;
      check(static_cast<int>(k), "send");
      p += k;
      n -= static_cast<std::size_t>(k);
    }
  }

  // The next report, waiting up to `timeout`. Throws if the server hung up.
  std::optional<wire::Report> receive(std::chrono::milliseconds timeout) {
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    while (in_.size() - used_ < sizeof(wire::Report)) {
      const auto left = std::chrono::duration_cast<std::chrono::milliseconds>(
          deadline - std::chrono::steady_clock::now());
      pollfd p{.fd = fd_.get(), .events = POLLIN, .revents = 0};
      if (::poll(&p, 1, static_cast<int>(std::max<std::int64_t>(left.count(), 0))) == 0) {
        return std::nullopt;
      }
      in_.erase(in_.begin(), in_.begin() + static_cast<std::ptrdiff_t>(used_));
      used_ = 0;
      const std::size_t have = in_.size();
      in_.resize(have + 65536);
      const ssize_t n = ::recv(fd_.get(), in_.data() + have, 65536, 0);
      in_.resize(have + static_cast<std::size_t>(std::max<ssize_t>(n, 0)));
      if (n == 0) throw std::runtime_error("the exchange closed the connection");
      if (n < 0 && !would_block()) check(-1, "recv");
    }
    wire::Report r;
    std::memcpy(&r, in_.data() + used_, sizeof r);
    used_ += sizeof r;
    return r;
  }

 private:
  Fd fd_;
  std::vector<char> in_;
  std::size_t used_ = 0;
};

}  // namespace cx
