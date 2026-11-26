# lobsim

[![CI](https://github.com/Tanmay16-cloud/lobsim/actions/workflows/ci.yml/badge.svg)](https://github.com/Tanmay16-cloud/lobsim/actions/workflows/ci.yml)

A low-latency limit order book matching engine in C++20, and an agent-based
market simulator built on top of it for market microstructure experiments.

> Status: **all 7 milestones complete.**
>
> - **Engine.** A single-instrument order book with price-time priority:
>   limit, market, stop and stop-limit orders, IOC/FOK/GTC, post-only,
>   icebergs, self-trade prevention, and L1/L2/L3 market data. 15-19
>   million requests/s on a laptop, about 130 ns median per request, and
>   zero heap allocations while trading (proven by a test).
> - **Exchange pipeline.** A binary-protocol gateway, lock-free queues,
>   and a matching thread that journals its input, so any session replays
>   exactly.
> - **Simulator.** A deterministic discrete-event market of six kinds of
>   trading agents. It reproduces the stylized facts of real returns, and
>   it drives experiments on tick size, maker-taker fees, fast market
>   makers, circuit breakers, Kyle's lambda and price impact
>   ([full report](docs/experiments.md)).
>
> Every part is checked against a reference model, a deterministic
> replay, or a statistic with a known answer.

## Architecture

```
 client bytes ──▶ gateway thread ──SPSC ring──▶ matching thread ──SPSC ring──▶ publisher thread
 (binary frames,  decode, validate,             journal (write-ahead),          execution reports,
  any chunking)   timestamp                     match, sequence reports         L2/L3 market data
                                                     │
                                                     ▼
                                       journal file ──▶ lobsim_replay (rebuilds every report)
```

```
 discrete-event simulator (one thread, simulated nanoseconds)
   agents ── wake: read the book, decide ──▶ orders ── + latency ──▶ order book ── fills ──▶ accounts
     zero-intelligence · noise · market makers          (same engine)     │
     momentum · value · informed  ◀── fundamental value (seeded news)     ├──▶ trade tape, quote samples ──▶ analytics
                                                                          └──▶ journal ──▶ lobsim_replay
```

## Roadmap

- [x] **1. Order book core.** Price-time priority matching of limit and
      market orders, cancels, and modifies that keep or lose queue priority
      by the usual exchange rules. Pool-allocated orders in intrusive FIFO
      queues per price, price levels in sorted vectors with the best price at
      the back. Verified by differential testing against a naive reference
      book over hundreds of thousands of random requests, with invariant
      checks after every step.
- [x] **2. Order types and market data.** IOC, FOK, post-only, iceberg,
      stop and stop-limit orders with cascading triggers; self-trade
      prevention (cancel resting, incoming or both); L2 level and L3
      order-by-order update streams, with consumers that rebuild L1/L2/L3
      views. The differential tests cover every order type, and also check
      after every request that the views rebuilt from market data alone
      match the book exactly.
- [x] **3. Performance.** A flat open-addressing order index (1.6-2.7x
      throughput over `std::unordered_map` by itself), orders packed into
      one 64-byte cache line, three interchangeable price-level layouts
      (sorted vector, bitmap-indexed array, `std::map`) all verified by the
      differential tests, cycle-counter latency histograms, and a test
      proving zero heap allocations while trading.
- [x] **4. Gateway and journal.** A little-endian binary protocol with
      strict validation, a gateway that reassembles frames split across
      reads, lock-free SPSC ring buffers between gateway, matching and
      publisher threads, and a checksummed write-ahead journal of the input
      that a crash can tear but not corrupt. A threaded run, a
      single-threaded replay, and a replay of the journal all produce
      identical report streams.
- [x] **5. Agent-based simulator.** A seeded discrete-event simulator in
      simulated nanoseconds, with per-agent order latency. Agents:
      zero-intelligence liquidity traders (Farmer et al.), heavy-tailed noise
      traders, inventory-aware market makers (Avellaneda-Stoikov), momentum
      traders, value traders with a latent demand curve, and informed
      traders who see the hidden fundamental value (Kyle). Also exact
      integer accounting, fees, a circuit breaker, and journaling for
      replay. It simulates about 5 million events/s: an 8-hour session of
      90 agents runs in under 2 seconds.
- [x] **6. Microstructure analytics.** Stylized facts (fat tails and
      their thinning with aggregation, Hill tail index, autocorrelation of
      returns and of absolute returns), spread and depth, pricing error
      against the fundamental, Kyle's lambda by regression, and power-law
      fits. Every estimator is tested on data whose answer is known.
- [x] **7. Experiments.** Tick size, maker-taker fees, fast market makers,
      circuit breakers, noise trading and Kyle's lambda, and metaorder
      price impact. Each design is compared across the same 16-64 seeds,
      with confidence intervals. One command regenerates the
      [report](docs/experiments.md) and its charts in about a minute.

## Design notes

**Prices are integers.** Prices are counted in ticks (`int64_t`), so price
comparisons are exact and never involve floating point.

**The order book.** Each resting order sits in a slot from an object pool
that hands out memory in chunks and recycles it through a free list. Slots
never move, so the id index and the per-price queues link to them with raw
pointers. Orders at one price form an intrusive doubly linked list, which
makes appending, cancelling from anywhere, and filling from the front all
O(1). Each side keeps its price levels in a `std::vector` sorted from worst
to best price. Almost all activity happens near the best price, so
inserting or removing a level there shifts only a few pointers, and the
busiest levels stay in cache.

**Performance layout.** Three choices carry most of the speed:

- *Flat order index.* `IdMap` is an open-addressing table of `{id, pointer}`
  pairs with linear probing. Lookups touch one cache line and never chase
  a pointer, and inserts never allocate. Deletion shifts later entries of
  the probe run back into the hole instead of leaving a tombstone, so
  churn never degrades lookups. Fibonacci hashing spreads the sequential
  ids exchanges hand out.
- *One cache line per order.* An order record is exactly 64 bytes and
  64-byte aligned, so touching an order costs one cache miss, never two.
  It fits because the price lives in the level, not in each order.
- *Pluggable price levels.* `OrderBook<Listener, Levels>` takes the level
  container as a parameter constrained by a `LevelStore` concept.
  `SortedVectorLevels` keeps levels in a vector with the best price at the
  back. `ArrayLevels` indexes levels directly by price, with a two-level
  bitmap (one bit per price, plus one bit per 64-price word) to find the
  next best price after the top level empties. This is the usual
  production layout. `MapLevels` is the textbook `std::map`, kept as a
  baseline.

**The pipeline.** Each stage runs on its own thread and the queues between
them are the only shared state. The matching thread owns the book
outright, so matching takes no locks: one thread per instrument fed by
queues is the usual design for exchange matching engines.

- *Protocol.* Every message is a frame: a 2-byte length, a 1-byte type,
  then a fixed payload written byte by byte in little-endian order, so
  no struct padding or host byte order leaks onto the wire. Each type has
  exactly one valid length, and the decoder range-checks every enum and
  flag field. A decoded message is always one the engine can act on, and
  each message has exactly one encoding.
- *Gateway.* It decodes a byte stream that can arrive in arbitrary pieces,
  as from a TCP socket, holding a split frame until the rest arrives. A
  frame with an undefined field value is skipped and counted. A wrong
  length or unknown type ends the session, since the stream can no longer
  be split into frames, which is also how exchange order-entry protocols
  handle it.
- *SPSC ring.* Producer and consumer each own one index, on separate cache
  lines. Each keeps a cached copy of the other's index and reads the
  shared one only when the ring looks full or empty. A producer can stage
  several items and publish them with one store, so the gateway publishes
  once per network read and the engine once per request. On its own, the
  ring moves 110-130 million items/s between two threads.
- *Journal.* The engine appends each request to the journal *before*
  acting on it. Matching is deterministic, so the input alone reproduces
  every output. Records carry a length and a CRC-32. A reader stops at the
  first record that is incomplete, fails its checksum or does not decode,
  and reports a torn tail, so a crash mid-write loses at most the record
  being written. `lobsim_replay` checks a journal, replays it, and
  summarizes the session.

**The simulator.** A discrete-event loop over one priority queue ordered
by (simulated time, sequence number). There are three kinds of event: an
agent wakes, a request reaches the exchange, or the recorder samples the
book. Simulated time is an integer number of nanoseconds.

- *Latency is modelled.* An agent decides using the book as it is when
  it wakes, but its orders arrive only after its latency, by which time
  the book may have moved. A test checks exactly that: a resting order
  the taker saw is cancelled while the taker's slow order is in flight.
- *Determinism by construction.* Each agent draws from its own random
  stream (xoshiro256** seeded from the seed and the agent's index). The
  fundamental value moves on a fixed time grid with a stream of its own.
  Adding an agent therefore changes nothing that happens before that
  agent first acts, and the news is the same in every arm of an
  experiment. The price-impact experiment relies on this: it compares
  each run against the same seed without the metaorder. The random
  distributions are written out by hand, because the standard library's
  distributions differ between compilers.
- *The fundamental value* is a random walk with jumps, switching at
  random between calm and stressed news regimes. Informed traders see
  it; everyone else infers it from prices.
- *Accounting is exact.* Order ids carry their agent's index in the top
  bits, so every fill is booked to its owner with no lookup. Cash is an
  integer count of ticks, and tests assert that positions and cash each
  sum to exactly zero across agents, and that every account can be
  rebuilt from the trade tape alone.
- *Exchange rules.* Fees per lot for makers and takers (negative fees
  are rebates), a tick size that agents' prices are rounded to (buys
  down, sells up), and a circuit breaker that halts trading when a trade
  prints too far from a reference price. During a halt only cancels are
  accepted, and rejected requests are not journaled.

| Agent | Behaviour |
|---|---|
| Zero-intelligence | Random limit orders a random distance behind the opposite best quote, random cancels, occasional small market orders. Most of the market's liquidity. |
| Noise | Market orders of random side, with Pareto-distributed sizes. |
| Market maker | Avellaneda-Stoikov: quotes around a reservation price skewed against inventory, with a hard inventory limit. Post-only; narrows its quotes by any maker rebate. |
| Momentum | Buys when a fast moving average is above a slow one, sells when below. |
| Value | Holds a position against moves away from a slow average price, beyond its own randomly drawn threshold. Together these form a V-shaped latent order book. |
| Informed | Sees the fundamental value; trades toward it in small IOC orders whenever the market is far enough away to cover any taker fee. |

**Events.** The book reports accepts, fills, cancels, replaces and rejects
to a listener supplied as a template parameter and constrained by a C++20
concept. The calls inline into the matching loop, so a listener with empty
methods costs nothing.

**Modify semantics.** Reducing quantity at the same price keeps an order's
place in its queue. Any price change or quantity increase sends the order
to the back, as if it had just arrived. If the new price crosses the
spread, it trades immediately.

**Order entry.** Every order is a `NewOrder`, built with designated
initializers:

```cpp
book.submit({.id = 7, .side = Side::Buy, .qty = 500, .tif = TimeInForce::IOC,
             .price = 10'050, .owner = 3, .stp = StpMode::CancelResting});
```

| Option | Behaviour |
|---|---|
| `Limit` / `Market` | Market orders trade at any price and never rest. |
| `Stop` / `StopLimit` | Wait off-book until a trade prints at or through the stop price, then become a market or limit order. |
| `GTC` / `IOC` / `FOK` | Rest the remainder, cancel it, or trade only if the whole order fills on arrival. |
| `post_only` | Rejected instead of trading on arrival, so the order is guaranteed to add liquidity. |
| `display` | Iceberg: only `display` is shown at a time, and the rest is a hidden reserve. |
| `owner` + `stp` | Self-trade prevention: cancel the resting order, the incoming order, or both. |

**Icebergs.** When an iceberg's visible peak fills, a new peak is taken
from its hidden reserve and the order goes to the back of its price's
queue, so the reserve never jumps ahead of orders that are displayed.
A large taker can still reach the reserve: it works through the orders
ahead, then trades with the refilled peak. Fill-or-kill orders count the
hidden reserve as fillable for that reason.

**Stops.** A stop triggers on *any* trade at or through its price during
an incoming order, not just the order's last trade, because a buy sweep
can print through a sell stop's price on its way up. Stops triggered by
one order then execute in a fixed order: buy stops before sell stops,
each side nearest trigger price first, then by arrival. Their own trades
can trigger more stops. A queue runs the cascade iteratively, so a long
cascade cannot overflow the stack.

**Fill-or-kill without rollback.** Before matching a FOK order, the book
walks the levels it would cross, following exactly the path matching
would take: self-trade prevention stopping early, and icebergs that refill
behind a blocking order. If that walk finds enough quantity, the order
matches; if not, nothing has changed, so nothing needs undoing. The
reference model checks this a different way: it actually runs the order
on a copy of its book.

**Market data.** Two update streams leave the book. L2 updates carry the
new visible quantity and order count at a price, sent once per touched
level per request. L3 updates follow individual visible orders: added at
the back of a queue, quantity changed in place, or removed. A consumer
sees an iceberg refill as a removal followed by an add, much as
order-by-order exchange feeds show a replenished reserve order. `DepthBook` (L1/L2) and `OrderFeedBook` (L3)
rebuild the book from these streams the way an exchange client would.
Hidden reserves never appear in either stream.

## Testing

- **Unit tests** for each matching rule: price priority, time priority,
  partial fills, sweeping several levels, market order remainders, the
  priority rules for modifies, and every reject path.
- **Differential tests** run long random request sequences against both
  the engine and `NaiveBook`, a deliberately simple reference that keeps
  orders in a flat list and scans it to find the best one. After every
  request, the two must have produced identical events and hold identical
  orders in identical priority order. The engine's structural invariants
  are checked after every request too: sorted levels, consistent links,
  level totals, no leaked pool slots, and a book that is never crossed.
  The workloads range from a three-tick price band, which crosses
  constantly, to a deep book spread over a thousand ticks. They mix in
  every order type, time in force, icebergs, post-only orders, stops, and
  four owners with random self-trade prevention modes. After every
  request, the test also checks that the L1, L2 and L3 views rebuilt from
  the market data streams alone equal the book's own.
  Every test runs against all three price-level layouts.
- **Allocation test.** A separate test binary replaces the global
  `operator new` with a counting version. After `reserve()`, 300,000 mixed
  requests (limits, markets, IOC, FOK, icebergs, post-only, self-trade
  prevention, cancels, modifies) must make zero heap allocations, on both
  the vector and array layouts. As a control, the `std::map` layout must be
  caught allocating, which shows the counter really sees allocations.
- **Data structure tests.** `IdMap` against `std::unordered_map` under
  heavy churn with long, wrapping probe runs. Each level layout against
  `std::set`, with prices placed on bitmap word and summary boundaries.
  The histogram's bucket math is checked exhaustively up to 200,000 for
  its 1/64 precision bound.
- **Pipeline tests.** Requests and reports survive an encode/decode round
  trip. 200,000 random and corrupted buffers never decode to anything but
  their own exact bytes. Every enum field is range-checked. The ring keeps
  3 million items in order through an 8-slot ring across two threads. The
  journal survives being cut at every byte offset of its last record and
  stops at a corrupted record. The gateway reassembles a stream fed in
  random pieces of 1 to 120 bytes. End to end, a three-thread run (gateway
  fed in random pieces, engine journaling, publisher collecting) must
  produce gap-free sequence numbers and exactly the same reports as a
  single-threaded replay and as a replay of its journal. The L2 book
  rebuilt by the publisher must equal the engine's.
- **Simulator tests.** Orders arrive exactly one latency after they are
  sent, and agents act on stale views. Open orders are tracked both in
  flight and resting. Prices snap to the tick grid in the safe direction.
  Maker and taker fees are charged correctly. The circuit breaker halts
  trading but lets cancels through. Cash, positions and volume are
  conserved, and every account can be rebuilt from the trade tape. The
  same seed gives an identical market. The fundamental path does not
  depend on the agents, and adding an agent leaves the others' behaviour
  untouched. A journaled simulation replays through the engine to the
  same trades, with halted requests excluded. Market makers hold their
  inventory limit. The default market shows the stylized facts.
- **Statistics tests.** Every estimator is checked against a case with a
  known answer: the Hill estimator on Pareto samples, autocorrelation of
  an AR(1) process, the kurtosis of the Laplace distribution, exact OLS and
  power-law fits, and Kyle's lambda on a synthetic market with a known
  impact slope. The random number generator's distributions match their
  theoretical moments.
- **Mutation checks.** Twenty-seven separately injected bugs are each
  caught. In the simulator and analytics: fills booked to the wrong side,
  latency ignored, buy prices rounded up, a halt that blocks cancels,
  halted requests journaled, maker and taker fees swapped, in-flight
  orders reported closed, an autocorrelation off by one lag, Kyle's
  lambda with the flow sign flipped, mid prices not carried over
  one-sided books, and a market maker ignoring its inventory limit. (That
  last one first slipped through: the Avellaneda-Stoikov skew alone kept
  inventory small, so the test now turns the skew off.) The other
  sixteen:
  In the pipeline: a ring that overwrites unread slots or trusts a stale
  index, a gateway that loses bytes after a split header, a journal reader
  that skips checksums, a gap in report sequence numbers, and a decoder
  that accepts an undefined time-in-force. (That last one first slipped
  through, which led to the test that range-checks every enum field.) In
  the book:
  icebergs keeping their priority on refill, FOK ignoring a self-trade
  block, stops checking only the final trade price, sell stops triggering
  in the wrong order, a missing L2 update when self-trade prevention
  removes an order, hash-map deletion without backward shift or with an
  off-by-one in the shift test, a bitmap summary bit left set, a
  next-price search that ignores its mask, and the array layout failing
  to update its best price.
- **Scenario tests** document each order type with exact expected event
  sequences: stop cascades, a sweep that triggers a stop at an
  intermediate price, iceberg refill priority, every self-trade prevention
  mode, and the exact market data update sequence.

## Code map

| Path | Contents |
|---|---|
| `include/lobsim/order_book.hpp` | The matching engine: order types, priority rules, market data events |
| `include/lobsim/levels.hpp`, `id_map.hpp`, `pool.hpp` | Price-level layouts, the flat order index, the object pool |
| `include/lobsim/market_data.hpp` | L1/L2/L3 book views rebuilt from market data |
| `include/lobsim/protocol.hpp`, `spsc_ring.hpp`, `journal.hpp`, `engine.hpp` | Wire protocol, lock-free ring, write-ahead journal, gateway and matching thread |
| `include/lobsim/sim/` | Simulator, agents, random numbers, analytics, scenarios |
| `tests/` | Unit, scenario, differential, pipeline, simulator and statistics tests |
| `bench/` | Order book and pipeline benchmarks |
| `tools/` | `lobsim_replay`, `lobsim_sim`, `lobsim_experiments` and its SVG chart writer |
| `docs/` | The generated experiment report and charts |

## Building

Requires CMake 3.20+ and a C++20 compiler (developed with MSVC 19.51; CI also builds with
GCC under AddressSanitizer and UBSan). GoogleTest is downloaded at configure time.

```sh
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build --config Release
ctest --test-dir build -C Release --output-on-failure
./build/bench_book            # build/Release/bench_book.exe with MSVC
./build/lobsim_sim            # simulate 8 hours of the default market and summarize it
./build/lobsim_experiments    # rerun every experiment, rewriting docs/experiments.md
```

`lobsim_sim` takes `--seed N`, `--minutes M`, `--tick T`, `--journal PATH`
(replayable with `lobsim_replay`) and `--csv DIR` (writes `trades.csv`
and `quotes.csv`). `lobsim_experiments --quick` runs a 4-seed version in
a few seconds.

## Benchmark

`bench_book` runs two generated workloads of 5 million requests each: 50%
limit orders (8% of them marketable), 35% cancels of live orders, 10%
modifies, and 5% market orders.

- *top-of-book*: prices within 20 ticks of a random-walking mid price, like a
  liquid instrument. About 65,000 resting orders on about 400 levels.
- *wide*: prices spread over 2,000 ticks either side, so levels are
  constantly created and destroyed deep in the book. About 565,000 resting
  orders on about 4,400 levels.

Throughput comes from an untimed run. Latencies come from a second run
that reads the CPU's cycle counter around each request (about 15 ns of
overhead included). Laptop, Windows 11, MSVC 19.51 `/O2`:

| Workload | Layout | Mreq/s | p50 | p99 | p99.9 |
|---|---|---|---|---|---|
| top-of-book | sorted vector | 15.2 | 128 ns | 474 ns | 775 ns |
| top-of-book | array | **18.8** | 129 ns | 487 ns | 871 ns |
| top-of-book | `std::map` | 16.4 | 123 ns | 468 ns | 724 ns |
| wide | sorted vector | 8.9 | 139 ns | 493 ns | 769 ns |
| wide | array | **13.5** | 133 ns | 493 ns | 820 ns |
| wide | `std::map` | 8.9 | 152 ns | 538 ns | 884 ns |

**What the numbers say.**

- The array layout wins both workloads, and wins by the most on the wide
  one, where a deep insert into the sorted vector moves thousands of
  pointers.
- Near the top of the book, all three layouts are within 25% of each
  other. The cost there is cache misses on orders and the index, not
  finding the level.
- The median latency is about twice the average time per request implied
  by throughput. Timing each request with fences stops the CPU from
  overlapping the memory accesses of consecutive requests, which it does
  in the untimed run.

**Where the speed came from.** Running the same benchmark with only the
order index swapped back to `std::unordered_map` isolates the index's
contribution:

| Workload | Layout | `unordered_map` index | `IdMap` | p99.9 before → after |
|---|---|---|---|---|
| top-of-book | sorted vector | 9.4 Mreq/s | 15.2 Mreq/s | 910 → 775 ns |
| wide | array | 5.1 Mreq/s | 13.5 Mreq/s | 2,307 → 820 ns |
| wide | `std::map` | 3.7 Mreq/s | 8.9 Mreq/s | 11,897 → 884 ns |

The node-based map allocates on every insert and adds a pointer chase to
every lookup. Its cost grows with the book: once half a million orders
rest, its nodes are scattered across memory and the slowest requests take
far longer.

## Pipeline benchmark

`bench_pipeline` runs the three-thread pipeline on the top-of-book
workload, with the journal off and on.

| Measurement | Result |
|---|---|
| Decode only (one thread) | 54 M requests/s |
| Match + generate reports (one thread, 3.1 reports per request) | 12.3 M requests/s |
| SPSC ring alone (two threads) | 110-130 M items/s |
| Gateway + engine, no publisher (two threads) | 7.8 M requests/s |
| Full pipeline, journal off / on (three threads) | 2.5-3.5 / 2.0-2.6 M requests/s |
| Order-to-ack latency at 1 M req/s, p50 | 0.5-0.7 µs |

**What these numbers are, and what they are not.** Each stage's
single-thread cost is stable and reproducible. The multi-threaded figures
are not, on this machine. The i5-1235U is a 15 W laptop chip with two
performance cores and eight much slower efficiency cores. With three
threads spinning, at least one lands on an efficiency core or shares a
performance core. The busy threads also use up the power budget, which
lowers every core's clock speed. That is why adding the third thread
halves throughput, why identical runs vary by 25%, and why the tail
latency (p99 from tens of microseconds to milliseconds) is dominated by OS
scheduling. Pinning threads made it worse: CPU 0 also services Windows
interrupts. Production engines run on isolated, fixed-frequency server
cores, where none of this applies. Batching ring publication, smaller
rings, and pinning were all measured; none changed the picture here.

**Known limitation.** With the journal on, the matching thread pauses to
write each full 1 MB buffer to the file. The fix is a separate journal
writer thread fed by its own ring, which takes file I/O off the matching
path entirely.

## Experiment results

The full tables, with 95% confidence intervals, are in
[docs/experiments.md](docs/experiments.md). Each design is compared on
the same seeds, so the agents and the news are identical across arms.
The headlines follow.

![mid price and fundamental](docs/img/price_path.svg)

**1. Stylized facts.** In an 8-hour session:

- *Fat tails.* Excess kurtosis is 19 for 10 s returns and falls to 4.4 at
  100 s, the thinning with aggregation seen in real data.
- *No return predictability.* Return autocorrelation at lags 1-3 is
  +0.04, −0.03 and −0.05.
- *Volatility clustering.* Absolute returns are autocorrelated: 0.20 at
  10 s, 0.05 at 100 s, still 0.03 at 5 minutes.
- *Price discovery.* The price tracks the hidden value within 2.7 ticks
  RMS.

Two caveats. The tails are fatter than real markets' (Hill index 2.3
against roughly 3-5). And the clustering comes from the news regimes
built into the fundamental rather than emerging from the agents.

![autocorrelation](docs/img/autocorrelation.svg)

**2. Tick size.** Raising the tick from 1 to 10 makes the book 30 times
deeper at the top, but uninformed traders pay 2.9 times as much per lot
(1.76 → 5.02 ticks), and pricing error rises by half. A coarse grid
trades cost for depth.

**3. Maker-taker fees.** A 0.2 maker rebate funded by a 0.3 taker fee
narrows the quoted spread (2.83 → 2.76). Yet the all-in cost to
uninformed takers *rises* (1.76 → 2.01 ticks per lot), and market maker
profits rise 23%. The inverted schedule does the opposite. Quoted spreads
understate trading costs under maker-taker pricing, which is the core of
the policy argument against it.

**4. Fast market makers.**

- Removing the two market makers widens the spread by 8% and raises
  uninformed trading costs by 11%.
- Making them 20 times faster than the default (50 µs latency, 100
  updates/s) helps no one: spreads, depth and pricing error are
  unchanged, and the fast makers earn about a quarter less.
- In this model, speed beyond a modest level buys nothing. One untested
  hypothesis: each reprice sends the quote to the back of the queue.

**5. Circuit breakers.** Tighter bands halt trading more often. A 0.2%
band halts 12.7 times an hour, for 21% of the time. The largest 60 s
price move does shrink (56 → 38 ticks), but pricing error triples (2.5 →
7.4 ticks). The breaker lowers measured volatility by stopping the
clock, while the true value keeps moving, so it delays price discovery
instead of preventing moves.

**6. Kyle's lambda.** Measured lambda is about 0.03 ticks per lot. More
noise traders do *not* lower it, contrary to Kyle's model. Kyle's
mechanism is adverse selection, and here the liquidity suppliers never
learn from order flow. Lambda tracks book depth instead: doubling the
zero-intelligence liquidity suppliers from 30 to 60 to 120 cuts it from
0.048 to 0.031 to 0.019.

**7. Price impact.**

- *Default population:* metaorders up to 38% of volume move the price by
  at most 2.5 ticks. Well-capitalized informed traders trade against any
  move away from the value.
- *Limited informed capital:* impact is large and concave, ∝
  Q^0.85±0.04, steepest at small sizes and flattening to a local slope
  of about 0.7 at the largest.
- *Why not the empirical square-root law (0.5):* the value traders' V-shaped
  latent book bends the curve. But zero-intelligence liquidity re-anchors
  to the moving price and adds a linear component, so the model falls
  short of a slope of 0.5.

![impact](docs/img/impact.svg)

## License

MIT
