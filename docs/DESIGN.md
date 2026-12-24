# Design notes

Read the code in this order: `types.hpp`, `price_bitmap.hpp`, `order_pool.hpp`, `order_book.hpp`, `ledger.hpp`, `engine.hpp`. Everything else is built around those six files.

## What is being traded

One creator's video is not interchangeable with another's, and an order book only works for things that are. So the contract is an amount of *views*, in one niche, delivered in one week. This is how electricity is traded: you buy megawatt-hours for a time slot, not the output of a particular turbine.

- One **lot** is 100 views.
- One **tick** is 1p of CPM (the price per 1,000 views).
- Price × lots is therefore in tenths of a penny. All money is a 64-bit integer, so there is no rounding.

## Order book

**Price levels are a flat array of 4,096 entries, not a tree.** Adding to a level is an array index. The cost is a fixed price range (1p to £40.95 CPM) and 256 KB for each instrument. That is fine for a market with a natural price range, and wrong for one where prices can grow a hundredfold.

**A bitmap finds the best price.** After the best level empties, the next one could be far away, and scanning the array would be slow. Each level has one bit, set while it holds orders. 64 words of 64 bits cover all levels, and one more word records which of those are non-zero. Finding the best price takes at most two count-zeros instructions.

**Orders live in one preallocated array.** Nothing is allocated while trading, so there are no unpredictable pauses. Links are 32-bit indices rather than 64-bit pointers, which helps an order fit in one 64-byte cache line.

**An order id says where the order is.** The low half is the array slot. The high half is a counter that goes up whenever the slot is freed. A lookup reads the slot and compares the counter, so an old id can never reach the slot's new occupant. The cost is that a client must wait for the id before it can cancel. Letting clients choose ids would avoid that, but needs a hash map.

## Matching rules

**Icebergs.** Only `peak` lots show at a time. When they trade, the next slice joins the back of the queue. Hidden size gets no priority, which is the price of hiding it.

**Fill-or-kill** has to know in advance whether it will fill. Usually that means adding up the opposite side. The hard case is a participant whose own order is in the queue, with "cancel the incoming order" chosen for self-trades. Matching would stop at that order, and an iceberg's hidden slices re-queue *behind* it. So only visible size in front of it counts. `fillable()` handles this, and `FokSeesThatHiddenSizeQueuesBehindItsOwnOrder` tests it.

**Changing an order** keeps its place in the queue only if the price is the same and the size goes down. Otherwise people could reserve a place with a tiny order and enlarge it later.

**Market orders** have a limit £2 past the best price, so a thin book cannot fill one at an absurd price.

**Auctions** pick the price that trades the most lots. Ties go to the smallest imbalance, then the price closest to the last trade, then the lowest. No bid and ask can still cross afterwards: if a pair did, moving the price towards them would have traded more, so the chosen price would not have been the maximum.

## Risk

A buy order reserves price × quantity from the brand's cash, and a sell order reserves lots from the creator's inventory. The check is one comparison, made before anything changes. Trades move cash one way and lots the other, so totals never change. The fuzz tests check this.

## Threads

Three threads, each owning its own data:

1. **I/O** reads sockets and validates requests.
2. **Engine** writes the journal, matches, and emits events.
3. **Feed** publishes market data and answers resend requests.

Each queue between them has exactly one writer and one reader, so two atomic indices are enough, with release/acquire ordering and no locks. The indices sit on separate cache lines, because otherwise every write by one thread would slow the other (false sharing). Each side also remembers the last value it saw of the other's index, and only re-reads it when the queue looks full or empty.

**Avoiding deadlock.** The I/O and engine threads feed each other. If both waited on a full queue, neither would ever move. So the I/O thread never waits: when the command queue is full it stops reading sockets, keeps draining reports, and lets TCP slow the clients down.

## Recovery

Commands are journalled **before** they are applied, and results are released after that. Anything a client has heard about is therefore in the journal.

- **Group commit.** Commands that arrive during one write share the next. This is why batches of 256 can reach over a million commands per second even with `fdatasync`.
- **Unfinished writes.** Each 64-byte record has a CRC-32C checksum and its position. A bad record at the end is an interrupted write, and is cut off. A bad record with good ones after it means lost history, so the server refuses to start.
- **Configuration.** The header stores the engine settings, because replaying with different ones would give a different state.
- **Subscribers survive too.** Replay also regenerates the public messages with the same numbers, so a subscriber can stay connected through a restart. After a power cut this needs `--sync`. Without it, commands already published could be lost.

## Market data

Every message has a sequence number. If a subscriber sees a jump, it ignores what follows and asks for the missing range. This resends some messages needlessly, but there is no reordering buffer to get wrong. An empty heartbeat carries the next number when the market is quiet, so losing the *last* packet is noticed as well.

The feed is anonymous. It carries no owners and no hidden sizes.

## How the numbers were measured

- **Replay.** Order flow is recorded once, then replayed into a new engine. Ids are deterministic, so recorded cancels still hit the right orders, and the random generator is outside the timed loop.
- **Same work.** Both books must trade exactly the same number of lots as the recording, or the benchmark fails.
- **Timer cost.** Reading the clock costs about as much as half a command. The median cost of an empty measurement is subtracted, and throughput is measured separately with no per-command timing.
- **Fair queues.** The load generator times each request from when it was *due*, not when it was sent. Otherwise a stall would delay later requests and hide itself (coordinated omission).

## Tried and dropped

**Prefetching.** The server handles commands in batches, so it could ask the CPU to load the next few orders early. Tested at 2, 4, 8 and 16 commands ahead, it made no difference beyond noise, so it was removed.

## What a production version would need

Authentication, a standby server fed by the journal, snapshots so recovery does not replay everything, and one engine thread per group of instruments. That last one is harder than it looks, because brands' cash is shared between instruments.
