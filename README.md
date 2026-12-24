# Creator Exchange

A stock-exchange-style matching engine in C++20, for a market that does not exist yet: advertising views from social media creators.

Brands buy creator sponsorships by email and negotiation, and nobody sees a market price. This project asks what it would look like if they traded like shares. A creator sells "1,000 views in modest fashion, week 3", a brand bids for them, and an agency makes a market in between.

It has the parts of a real exchange:

- **Matching engine** with price-time priority, auctions, icebergs, fill-or-kill and self-trade prevention
- **Risk checks** before every order, so brands cannot overspend and creators cannot sell views they do not have
- **Write-ahead journal** that rebuilds the exact state after a crash
- **TCP order entry** and a **UDP market data feed** that repairs its own packet loss
- **Market simulation** sized from 1,186 real YouTube channels

**15–35 million commands per second** on one core, median latency about 50 ns. That is 2.7–5.7× a textbook `std::map` order book on the same orders.

```
FASHION-W1    traded 300300 views

      CPM      views
  £ 12.77       1100  ██████████
  £ 12.76       4400  ████████████████████████████████████████
  £ 12.74       4400  ████████████████████████████████████████
  £ 12.70       1300  ███████████
  £ 12.67        300  ██
  ------- last £12.58
  £ 12.60       1500  █████████████
  £ 12.59       4000  ████████████████████████████████████
  £ 12.57        300  ██
  £ 12.52       4200  ██████████████████████████████████████
  £ 12.50       2500  ██████████████████████
```

*`cx_viewer`, showing a live book rebuilt from the public feed.*

## How it works

```mermaid
flowchart LR
  C[Clients] <-->|TCP| IO[I/O thread<br/>epoll]
  IO -->|lock-free queue| E[Engine thread<br/>journal, then match]
  E -->|lock-free queue| IO
  E -->|lock-free queue| F[Feed thread]
  F -->|UDP, numbered| S[Subscribers]
  S -.->|resend request| F
  E --> J[(Journal)]
  J -.->|replay after a crash| E
```

The engine is a deterministic state machine: the same commands always give the same results. Most of the design follows from that.

- **Matching needs no locks.** One thread owns all the books. The other threads talk to it through single-producer, single-consumer queues.
- **The log of commands is the database.** Recovery replays it.
- **The engine can be checked against a second one.** Both get the same random commands and must give the same answers.

The order book avoids searching and allocating:

| Need | Structure | Cost |
|---|---|---|
| Best price | Two-level bitmap over 4,096 price ticks | At most two bit-scan instructions |
| Orders at a price | Linked list through a preallocated array | O(1) add and remove |
| Find an order by id | The id contains its array slot and a reuse counter | One array access, no hash map |

[docs/DESIGN.md](docs/DESIGN.md) explains each choice, what it costs, and what was tried and dropped.

## Results

Measured on a shared 4-core cloud VM (Intel Xeon, 2.3 GHz) with GCC 13. Throughput varies by up to 2× between runs on this machine, so the ranges below cover two full runs. The comparison with `std::map` alternates between the two designs, so it is steadier.

### Speed

| Order book | Engine | `std::map` book | Ratio |
|---|---|---|---|
| 1 instrument, 1,000 open orders | 30–35 M/s | 11–12 M/s | 2.7–2.9× |
| 24 instruments, 1,000 each | 27–29 M/s | 7.2–7.4 M/s | 3.7–4.0× |
| 24 instruments, 10,000 each | 15–20 M/s | 2.6–4.1 M/s | 4.8–5.7× |

The traffic is 48% new orders, 42% cancels, 5% changes and 5% aggressive orders. The `std::map` book skips balance checks and reporting, so it does less work per order.

| Latency per command (24 × 1,000 orders) | p50 | p90 | p99 | p99.9 |
|---|---|---|---|---|
| All commands | 53 ns | 98 ns | 222 ns | 417 ns |
| New order | 46 ns | 83 ns | 217 ns | 410 ns |
| Cancel | 59 ns | 82 ns | 198 ns | 389 ns |
| Aggressive order | 89 ns | 163 ns | 288 ns | 514 ns |

| Other parts | |
|---|---|
| Journal, surviving a process crash | 24–27 M commands/s |
| Journal, surviving a power cut (`fdatasync` every 256) | 1.2–1.7 M commands/s |
| Recovery from the journal | 17–22 M commands/s |
| TCP round trip at 20,000 orders/s, `--spin` | median 29 µs, p99 3.6 ms |

The TCP tail is poor because the client and the server's three threads share four virtual cores.

### Would an agency help this market?

`cx_simulate` runs the same 2,000 random days with and without an agency quoting both sides. Fashion niche, mean ± 95% confidence interval:

| | Without agency | With agency | Difference |
|---|---|---|---|
| Quoted spread | 1.86% | 1.50% | −0.36 ± 0.01 |
| Time with both a bid and an offer | 93.5% | 98.9% | +5.4 ± 0.2 |
| Market orders filled | 85.3% | 90.8% | +5.6 ± 0.1 |

The agency earns £19 a day on average, trading 5,000 views at a time.

### How should a brand buy 200,000 views?

Cost above fair value when the order started:

| Strategy | Fashion | Faith | Family |
|---|---|---|---|
| All at once | 4.4% | 10.7% | 1.7% |
| Evenly over 4 hours | 2.9% | 11.2% | 1.3% |
| Resting bids, paying up only if late | **1.3%** | **10.4%** | **0.0%** |

Patience pays where the order is small compared with the market. Faith creators have fewer views each, so 200,000 is a large share of that market and every strategy is expensive.

**What is real and what is assumed:** only the order sizes come from data, through the [Creator Matching Engine](https://github.com/ebdrofficial/creator-matching-engine) crawl ([data/niches.csv](data/niches.csv), aggregates only). Prices, volatility and trader behaviour are assumptions, listed in `Model` in [apps/simulate.cpp](apps/simulate.cpp). These results describe the model, not the real sponsorship market.

## Testing

- **Differential fuzzing.** Random commands go to the engine and to [a slow, simple one](tests/reference_engine.hpp) that shares no matching code. Every event must match. 300 seeds × 20,000 commands gave no differences.
- **Conservation.** Trading must never create or destroy money or views.
- **Crash recovery.** The journal is cut at every byte of its last three records, and must recover to the last complete command each time.
- **Packet loss.** A subscriber that loses a third of its packets must still rebuild the exact book.
- **Sanitizers.** CI runs everything under AddressSanitizer, UndefinedBehaviorSanitizer and ThreadSanitizer.

## Try it

Needs Linux on x86-64, CMake 3.24+ and GCC 13+ or Clang 18+.

```bash
cmake -S . -B build -G Ninja && cmake --build build
ctest --test-dir build

build/cx_server --journal /tmp/exchange.journal      # terminal 1
build/cx_loadgen --clients 3 --rate 5000             # terminal 2
build/cx_viewer --instrument 0                       # terminal 3

build/cx_simulate                                    # the experiments above
build/cx_bench                                       # the speed tables above
```

Kill the server with `kill -9` while orders are flowing, then start it again with the same journal. It carries on from the last order.

## Limits

This is a learning project, not a production exchange. There is no login security, so it listens on localhost only. There is no standby server, and the journal is never compacted, so recovery time grows with history. A subscriber can only catch up on the last million messages.
