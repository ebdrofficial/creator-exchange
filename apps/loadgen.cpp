// Sends orders to a running exchange at a fixed rate and measures round-trip times.
//
// Requests go out on a timetable, whether or not earlier ones were answered, and the
// clock starts when a request was *due*. If the server stalls, every request held up
// by the stall counts as slow. Timing from the actual send would hide this
// ("coordinated omission").
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <exception>
#include <mutex>
#include <random>
#include <thread>
#include <vector>

#include "args.hpp"
#include "cx/client.hpp"
#include "cx/histogram.hpp"
#include "cx/spsc_ring.hpp"

namespace {

using namespace cx;
using Clock = std::chrono::steady_clock;

struct Load {
  Endpoint server;
  double rate = 0;  // requests per second, per client
  std::uint64_t requests = 0;
  std::uint32_t instruments = 0;
};

Histogram run_client(const Load& load, ParticipantId id) {
  Client client(load.server, id);
  SpscRing<OrderId> open(1u << 16);  // orders the receiver has seen accepted
  const auto start = Clock::now() + std::chrono::milliseconds(50);
  const auto due = [&](std::uint64_t k) {
    return start + std::chrono::nanoseconds(
                       static_cast<std::int64_t>(static_cast<double>(k) * 1e9 / load.rate));
  };

  std::jthread sender([&] {
    std::mt19937_64 rng(id);
    double mid = 1250;
    for (std::uint64_t k = 0; k < load.requests; ++k) {
      wire::Request r;
      r.token = k;
      mid += 0.05 * std::normal_distribution<>(0, 1)(rng);
      r.instrument = static_cast<InstrumentId>(rng() % load.instruments);
      r.side = rng() % 2 == 0 ? Side::Buy : Side::Sell;
      const auto away = static_cast<Price>(rng() % 30) - 2;  // now and then it crosses
      r.price = static_cast<Price>(mid) + (r.side == Side::Buy ? -away : away);
      r.qty = static_cast<Qty>(1 + rng() % 50);
      r.type = wire::RequestType::New;
      OrderId old = 0;
      if (rng() % 2 == 0 && open.try_pop(old)) {
        r.type = wire::RequestType::Cancel;
        r.order = old;
      }
      while (Clock::now() < due(k)) {
        if (due(k) - Clock::now() > std::chrono::microseconds(200)) {
          std::this_thread::sleep_for(std::chrono::microseconds(50));
        }
      }
      client.send(r);
    }
  });

  // Only new orders are timed: a report on a cancelled order carries that order's token.
  Histogram latency;
  auto last_report = Clock::now();
  while (true) {
    const auto r = client.receive(std::chrono::milliseconds(500));
    const auto now = Clock::now();
    if (!r) {
      if (now > due(load.requests) && now - last_report > std::chrono::milliseconds(400)) break;
      continue;
    }
    last_report = now;
    if (r->type != wire::ReportType::Accepted) continue;
    open.try_push(r->order);
    latency.add(static_cast<std::uint64_t>(
        std::chrono::duration_cast<std::chrono::nanoseconds>(now - due(r->token)).count()));
  }
  return latency;
}

}  // namespace

int main(int argc, char** argv) try {
  const Args args(argc, argv,
                  "cx_loadgen [--port 9000] [--clients 1] [--rate 20000] [--seconds 10]\n"
                  "           [--instruments 24]    (--rate is per client)");
  Load load;
  load.server.port = static_cast<std::uint16_t>(args.number("--port", 9000));
  load.rate = static_cast<double>(std::max<std::uint64_t>(args.number("--rate", 20000), 1));
  load.requests = static_cast<std::uint64_t>(load.rate) * args.number("--seconds", 10);
  load.instruments = static_cast<std::uint32_t>(args.number("--instruments", 24));
  const auto clients = static_cast<ParticipantId>(args.number("--clients", 1));

  std::mutex print;
  std::atomic<bool> failed{false};
  std::vector<std::jthread> threads;
  for (ParticipantId id = 0; id < clients; ++id) {
    threads.emplace_back([&, id] {
      try {
        const Histogram h = run_client(load, id);
        const auto us = [&](double q) { return static_cast<double>(h.quantile(q)) / 1000; };
        const std::scoped_lock lock(print);
        std::printf(
            "client %u: %lu orders timed, round trip p50 %.0f us, p99 %.0f us, p99.9 %.0f us\n", id,
            h.count(), us(0.5), us(0.99), us(0.999));
      } catch (const std::exception& e) {
        std::fprintf(stderr, "client %u: %s\n", id, e.what());
        failed = true;
      }
    });
  }
  threads.clear();
  return failed ? 1 : 0;
} catch (const std::exception& e) {
  std::fprintf(stderr, "cx_loadgen: %s\n", e.what());
  return 1;
}
