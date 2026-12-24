#include "cx/server.hpp"

#include <sys/epoll.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cstring>
#ifdef __x86_64__
#include <immintrin.h>
#endif

namespace cx {
namespace {

constexpr std::size_t kMaxUnsent = 4u << 20;  // a client this far behind is disconnected

inline void cpu_pause() {
#ifdef __x86_64__
  _mm_pause();
#endif
}

// What a thread does when it finds no work: spin first, because more is probably about
// to arrive, then give the core away. Waking up costs at most ~50us plus scheduling.
class Idle {
 public:
  explicit Idle(bool always_spin) : always_spin_(always_spin) {}
  void reset() { rounds_ = 0; }
  void wait() {
    if (always_spin_ || rounds_ < 2'000) {
      ++rounds_;
      cpu_pause();
    } else {
      std::this_thread::sleep_for(std::chrono::microseconds(50));
    }
  }

 private:
  bool always_spin_;
  int rounds_ = 0;
};

}  // namespace

Server::Server(const ServerConfig& config)
    : config_(config),
      engine_(config.engine),
      listener_(open_socket(SOCK_STREAM | SOCK_NONBLOCK)),
      epoll_(check(::epoll_create1(EPOLL_CLOEXEC), "epoll_create1")),
      by_participant_(config.engine.participants, nullptr) {
  std::vector<Command> history;
  std::uint64_t session = 0;
  if (!config_.journal_path.empty()) {
    journal_ = std::make_unique<Journal>(config_.journal_path, config_.engine, config_.durability,
                                         [&](const Command& c) { history.push_back(c); });
    session = journal_->id();
  } else {
    session =
        static_cast<std::uint64_t>(std::chrono::system_clock::now().time_since_epoch().count());
  }
  recovered_ = history.size();
  if (history.empty()) {
    history = config_.bootstrap;
    if (journal_) {
      for (const Command& c : history) journal_->append(c);
      journal_->commit();
    }
  }

  // Replaying regenerates the public messages too, with the same numbers. Subscribers
  // can therefore stay connected across a crash and carry on where they were.
  feed_ = std::make_unique<FeedPublisher>(session, config_.feed);
  for (const Command& c : history) {
    engine_.apply(c, [&](const Event& e) { feed_->restore(e); });
  }

  set_option(listener_, SOL_SOCKET, SO_REUSEADDR, 1);
  bind_to(listener_, config_.orders);
  check(::listen(listener_.get(), 64), "listen");
  watch(listener_.get(), EPOLLIN, EPOLL_CTL_ADD);

  feed_thread_ = std::thread([this] { feed_loop(); });
  engine_thread_ = std::thread([this] { engine_loop(); });
  io_thread_ = std::thread([this] { io_loop(); });
}

Server::~Server() { stop(); }

// Stop in the order data flows, so each stage can finish what the last one sent it.
void Server::stop() {
  if (!io_thread_.joinable()) return;
  stop_io_ = true;
  io_thread_.join();
  stop_engine_ = true;
  engine_thread_.join();
  stop_feed_ = true;
  feed_thread_.join();
}

// --- Engine thread -----------------------------------------------------------

void Server::engine_loop() {
  Idle idle(config_.spin);
  std::array<Command, 256> batch;
  const auto emit = [this](const Event& e) {
    while (!public_.try_push(e)) cpu_pause();  // the feed thread always drains
    if (e.type == EventType::Rested || e.type == EventType::PhaseChanged) return;
    // The I/O thread never waits for us, so this cannot deadlock. Once it has stopped,
    // there is nobody left to report to.
    while (!reports_.try_push(e) && !stop_io_.load(std::memory_order_relaxed)) cpu_pause();
  };
  while (true) {
    const bool stopping = stop_engine_.load();  // read before looking for work
    std::size_t n = 0;
    while (n < batch.size() && commands_.try_pop(batch[n])) ++n;
    if (n == 0) {
      if (stopping) return;
      idle.wait();
      continue;
    }
    idle.reset();
    // Group commit: one write covers every command that queued up during the last one.
    // If the disk fails this throws and the process dies, which is deliberate: an
    // exchange that cannot record orders must not accept them.
    if (journal_) {
      for (std::size_t i = 0; i < n; ++i) journal_->append(batch[i]);
      journal_->commit();
    }
    for (std::size_t i = 0; i < n; ++i) engine_.apply(batch[i], emit);
  }
}

// --- Feed thread -------------------------------------------------------------

void Server::feed_loop() {
  using Clock = std::chrono::steady_clock;
  Idle idle(config_.spin);
  auto last_send = Clock::now();
  while (true) {
    const bool stopping = stop_feed_.load();
    Event e;
    int n = 0;
    while (n < 1024 && public_.try_pop(e)) {
      feed_->add(e);
      ++n;
    }
    feed_->serve_retransmits();
    if (n > 0) {
      feed_->flush();
      last_send = Clock::now();
      idle.reset();
      continue;
    }
    if (stopping) return;
    if (Clock::now() - last_send > std::chrono::milliseconds(20)) {
      feed_->heartbeat();
      last_send = Clock::now();
    }
    idle.wait();
  }
}

// --- I/O thread --------------------------------------------------------------

void Server::watch(int fd, std::uint32_t events, int operation) {
  epoll_event ev{};
  ev.events = events;
  ev.data.fd = fd;
  check(::epoll_ctl(epoll_.get(), operation, fd, &ev), "epoll_ctl");
}

// This thread must never block on the engine: the engine may be waiting for it to
// drain reports_. When commands_ is full it stops reading sockets instead, and TCP
// flow control pushes back on the clients.
void Server::io_loop() {
  Idle idle(config_.spin);
  std::array<epoll_event, 64> ready;
  while (!stop_io_.load(std::memory_order_relaxed)) {
    bool worked = false;

    push_pending();
    if (pending_.empty()) {
      const int n = ::epoll_wait(epoll_.get(), ready.data(), static_cast<int>(ready.size()), 0);
      for (int i = 0; i < n; ++i) {
        worked = true;
        const int fd = ready[static_cast<std::size_t>(i)].data.fd;
        const std::uint32_t what = ready[static_cast<std::size_t>(i)].events;
        if (fd == listener_.get()) {
          accept_clients();
          continue;
        }
        Session& s = *sessions_.at(fd);
        bool ok = true;
        if ((what & EPOLLOUT) != 0) ok = flush_output(s);
        if (ok && (what & (EPOLLIN | EPOLLHUP | EPOLLERR)) != 0) ok = read_requests(s);
        if (!ok) doomed_.push_back(fd);
      }
      push_pending();
    }

    Event e;
    for (int n = 0; n < 4096 && reports_.try_pop(e); ++n) {
      worked = true;
      route(e);
    }
    for (const int fd : dirty_) {
      if (!flush_output(*sessions_.at(fd))) doomed_.push_back(fd);
    }
    dirty_.clear();
    for (const int fd : doomed_) close_session(fd);
    doomed_.clear();

    if (worked)
      idle.reset();
    else
      idle.wait();
  }
  while (!pending_.empty()) push_pending();  // the engine thread is still running
}

void Server::accept_clients() {
  while (true) {
    const int fd = ::accept4(listener_.get(), nullptr, nullptr, SOCK_NONBLOCK | SOCK_CLOEXEC);
    if (fd < 0) return;
    auto s = std::make_unique<Session>();
    s->fd = Fd(fd);
    set_option(s->fd, IPPROTO_TCP, TCP_NODELAY, 1);
    watch(fd, EPOLLIN, EPOLL_CTL_ADD);
    sessions_.emplace(fd, std::move(s));
  }
}

bool Server::read_requests(Session& s) {
  std::array<std::byte, 16384> chunk;
  const ssize_t n = ::recv(s.fd.get(), chunk.data(), chunk.size(), 0);
  if (n == 0) return false;
  if (n < 0) return would_block();
  s.in.insert(s.in.end(), chunk.begin(), chunk.begin() + n);

  std::size_t used = 0;
  for (; s.in.size() - used >= sizeof(wire::Request); used += sizeof(wire::Request)) {
    wire::Request r;
    std::memcpy(&r, s.in.data() + used, sizeof r);
    if (!on_request(s, r)) return false;
  }
  s.in.erase(s.in.begin(), s.in.begin() + static_cast<std::ptrdiff_t>(used));
  return true;
}

bool Server::on_request(Session& s, const wire::Request& r) {
  if (r.type == wire::RequestType::Login) {
    // No passwords: this is a demo that listens on localhost.
    if (s.logged_in || r.participant >= by_participant_.size()) return false;
    if (by_participant_[r.participant] != nullptr) return false;
    s.participant = r.participant;
    s.logged_in = true;
    by_participant_[r.participant] = &s;
    send_report(s.participant, {.type = wire::ReportType::LoggedIn, .token = r.token});
    return true;
  }
  if (!s.logged_in) return false;
  const auto command = wire::to_command(r, s.participant);
  if (!command) return false;
  pending_.push_back(*command);
  return true;
}

void Server::push_pending() {
  while (!pending_.empty() && commands_.try_push(pending_.front())) pending_.pop_front();
}

// A client that vanishes cannot manage its orders, so they are cancelled for it.
void Server::close_session(int fd) {
  const auto it = sessions_.find(fd);
  if (it == sessions_.end()) return;  // listed twice in one round
  const Session& s = *it->second;
  if (s.logged_in) {
    by_participant_[s.participant] = nullptr;
    Command c;
    c.type = CommandType::CancelAll;
    c.participant = s.participant;
    pending_.push_back(c);
  }
  sessions_.erase(it);  // closes the socket, which also removes it from epoll
}

void Server::route(const Event& e) {
  wire::Report r;
  r.side = e.side;
  r.reason = e.reason;
  r.instrument = e.instrument;
  r.price = e.price;
  r.qty = e.qty;
  r.leaves = e.leaves;
  r.order = e.order;
  r.token = e.token;
  switch (e.type) {
    case EventType::Accepted: r.type = wire::ReportType::Accepted; break;
    case EventType::Rejected: r.type = wire::ReportType::Rejected; break;
    case EventType::Reduced: r.type = wire::ReportType::Reduced; break;
    case EventType::Removed: r.type = wire::ReportType::Removed; break;
    case EventType::Trade: {
      r.type = wire::ReportType::Filled;
      wire::Report other = r;
      other.side = opposite(e.side);
      other.leaves = e.contra_leaves;
      other.order = e.contra;
      other.token = e.contra_token;
      send_report(e.contra_owner, other);
      break;
    }
    case EventType::Rested:
    case EventType::PhaseChanged:
    case EventType::Deposited: return;
  }
  send_report(e.owner, r);
}

void Server::send_report(ParticipantId to, const wire::Report& r) {
  if (to >= by_participant_.size() || by_participant_[to] == nullptr) return;
  Session& s = *by_participant_[to];
  if (s.out.empty()) dirty_.push_back(s.fd.get());
  const auto* bytes = reinterpret_cast<const std::byte*>(&r);
  s.out.insert(s.out.end(), bytes, bytes + sizeof r);
}

bool Server::flush_output(Session& s) {
  std::size_t sent = 0;
  while (sent < s.out.size()) {
    const ssize_t n = ::send(s.fd.get(), s.out.data() + sent, s.out.size() - sent, MSG_NOSIGNAL);
    if (n < 0) {
      if (would_block()) break;
      return false;
    }
    sent += static_cast<std::size_t>(n);
  }
  s.out.erase(s.out.begin(), s.out.begin() + static_cast<std::ptrdiff_t>(sent));
  if (s.out.size() > kMaxUnsent) return false;
  const bool wants_write = !s.out.empty();
  if (wants_write != s.wants_write) {
    watch(s.fd.get(), wants_write ? EPOLLIN | EPOLLOUT : EPOLLIN, EPOLL_CTL_MOD);
    s.wants_write = wants_write;
  }
  return true;
}

}  // namespace cx
