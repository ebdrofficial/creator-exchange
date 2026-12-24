// Runs the exchange until Ctrl-C.
#include "cx/server.hpp"

#include <csignal>
#include <cstdio>
#include <exception>

#include "args.hpp"
#include "cx/market.hpp"

int main(int argc, char** argv) try {
  using namespace cx;
  const Args args(argc, argv,
                  "cx_server [--port 9000] [--feed-host 239.1.1.1] [--feed-port 9001]\n"
                  "          [--journal FILE] [--sync] [--spin] [--data data/niches.csv]\n"
                  "  --sync  flush the journal to disk, so orders survive a power cut\n"
                  "  --spin  never sleep when idle: lower latency, three busy cores");
  const auto niches = load_niches(args.text("--data", "data/niches.csv"));

  ServerConfig config;
  config.engine.instruments = static_cast<std::uint32_t>(niches.size()) * kWeeks;
  config.engine.participants = 256;
  config.engine.max_open_orders = 1u << 20;
  config.orders.port = static_cast<std::uint16_t>(args.number("--port", 9000));
  config.feed.host = args.text("--feed-host", "239.1.1.1");
  config.feed.port = static_cast<std::uint16_t>(args.number("--feed-port", 9001));
  config.journal_path = args.text("--journal", "");
  config.durability = args.flag("--sync") ? Durability::Disk : Durability::Process;
  config.spin = args.flag("--spin");

  // A new exchange starts with every participant funded and every market open.
  for (ParticipantId p = 0; p < config.engine.participants; ++p) {
    config.bootstrap.push_back(
        {.amount = 1'000'000'000'000, .participant = p, .type = CommandType::DepositCash});
    for (InstrumentId i = 0; i < config.engine.instruments; ++i) {
      config.bootstrap.push_back({.amount = 100'000'000,
                                  .participant = p,
                                  .instrument = i,
                                  .type = CommandType::DepositLots});
    }
  }
  for (InstrumentId i = 0; i < config.engine.instruments; ++i) {
    config.bootstrap.push_back(
        {.instrument = i, .type = CommandType::SetPhase, .phase = Phase::Continuous});
  }

  // Block the signals before any thread starts, so only sigwait below receives them.
  sigset_t signals;
  sigemptyset(&signals);
  sigaddset(&signals, SIGINT);
  sigaddset(&signals, SIGTERM);
  pthread_sigmask(SIG_BLOCK, &signals, nullptr);

  Server server(config);
  std::printf("orders on 127.0.0.1:%u, feed on %s:%u, %u instruments, %lu commands recovered\n",
              server.port(), config.feed.host.c_str(), config.feed.port, config.engine.instruments,
              server.recovered_commands());
  std::fflush(stdout);

  int signal = 0;
  sigwait(&signals, &signal);
  server.stop();
  std::printf("stopped; state hash %016lx\n", server.engine().state_hash());
} catch (const std::exception& e) {
  std::fprintf(stderr, "cx_server: %s\n", e.what());
  return 1;
}
