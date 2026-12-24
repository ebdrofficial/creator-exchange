// The exchange as a running process: three threads joined by lock-free queues.
//
//   clients <-TCP-> [ I/O thread ] --commands--> [ engine thread ] --events--> [ feed thread ]
//   -UDP->
//                         ^                        journal, match                 retransmits
//                         +-------- reports -------------+
//
// Only the engine thread touches the engine, so matching needs no locks.
#pragma once

#include <atomic>
#include <cstdint>
#include <deque>
#include <memory>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

#include "cx/engine.hpp"
#include "cx/feed.hpp"
#include "cx/journal.hpp"
#include "cx/net.hpp"
#include "cx/spsc_ring.hpp"

namespace cx {

struct ServerConfig {
  EngineConfig engine;
  Endpoint orders;           // TCP; port 0 picks a free one
  Endpoint feed;             // UDP; unicast or multicast
  std::string journal_path;  // empty: run without a journal
  Durability durability = Durability::Process;
  bool spin = false;               // never sleep when idle: lowest latency, three busy cores
  std::vector<Command> bootstrap;  // run once, when the journal is empty
};

class Server {
 public:
  explicit Server(const ServerConfig& config);
  ~Server();  // finishes every command already accepted, then stops
  Server(const Server&) = delete;
  Server& operator=(const Server&) = delete;

  std::uint16_t port() const { return local_port(listener_); }
  std::uint64_t recovered_commands() const { return recovered_; }
  // Safe to call only after stop().
  const Engine& engine() const { return engine_; }
  void stop();

 private:
  struct Session {
    Fd fd;
    ParticipantId participant = 0;
    bool logged_in = false;
    bool wants_write = false;
    std::vector<std::byte> in;
    std::vector<std::byte> out;
  };

  void io_loop();
  void engine_loop();
  void feed_loop();

  void accept_clients();
  bool read_requests(Session& s);  // false: the session must be closed
  bool on_request(Session& s, const wire::Request& r);
  bool flush_output(Session& s);
  void close_session(int fd);
  void route(const Event& e);
  void send_report(ParticipantId to, const wire::Report& r);
  void push_pending();
  void watch(int fd, std::uint32_t events, int operation);

  ServerConfig config_;
  Engine engine_;
  std::unique_ptr<FeedPublisher> feed_;
  std::unique_ptr<Journal> journal_;
  std::uint64_t recovered_ = 0;

  SpscRing<Command> commands_{1u << 14};  // I/O -> engine
  SpscRing<Event> reports_{1u << 16};     // engine -> I/O
  SpscRing<Event> public_{1u << 16};      // engine -> feed

  // I/O thread only.
  Fd listener_;
  Fd epoll_;
  std::unordered_map<int, std::unique_ptr<Session>> sessions_;
  std::vector<Session*> by_participant_;
  std::vector<int> dirty_;       // sessions with new output this round
  std::vector<int> doomed_;      // sessions to close at the end of this round
  std::deque<Command> pending_;  // accepted from sockets, not yet in commands_

  std::atomic<bool> stop_io_{false};
  std::atomic<bool> stop_engine_{false};
  std::atomic<bool> stop_feed_{false};
  std::thread io_thread_, engine_thread_, feed_thread_;
};

}  // namespace cx
