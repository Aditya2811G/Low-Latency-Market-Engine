# Market Engine

A single-threaded matching engine for one instrument, in one C++14 file with no dependencies.
It matches by price-time priority and supports limit, IOC and market orders, cancel, and reduce.

## Build and run

Needs GCC or Clang.

```bash
g++ -O3 -std=c++14 main.cpp -o engine
./engine          # self-tests, then benchmark
./engine test     # self-tests only
./engine bench    # benchmark only
```

## Design

| Decision | Why |
|---|---|
| **Price levels in a flat array** of 4096 ticks | A level is reached by index, with no tree to walk. Exchanges have daily price bands, so a fixed range is realistic. |
| **Two-level bitmap** of non-empty levels | The next best price is found with two count-trailing-zeros instructions, however far away it is. |
| **Bids stored mirrored** | The best price is the lowest index on both sides, so buys and sells share one matching loop. |
| **Pre-allocated order slots with a free list** | Nothing is allocated while matching, so there are no allocator or rehash pauses. |
| **Queue links are slot numbers, not pointers** | An order fits in 32 bytes, two per cache line. |
| **Order ID = generation + slot number** | Cancel needs no hash map. When a slot is freed its generation goes up, so an old ID can never cancel the slot's next order. |

| Operation | Cost |
|---|---|
| Add, cancel, reduce, best price | O(1) |
| Match | O(1) per resting order traded or level emptied |

## Rules

- Trades happen at the resting order's price.
- A partly filled or reduced order keeps its place in the queue.
- The unfilled part of an IOC or market order is dropped.
- Orders with zero quantity or a price outside the band are rejected, as are limit orders when the book is full.

## Testing

Nine tests cover priority, partial fills, cancels, stale IDs, IOC and market orders, empty levels, reduce and
rejections. A tenth plays 25 random streams of 4,000 events into the engine and into a deliberately simple
book, and compares trades and book state after every event.

## Benchmark

1,000,000 generated events: 50% limit, 37% cancel, 5% reduce, 5% IOC, 3% market, around a mid price that
drifts randomly. The seed is fixed, so every machine gets the same events. Throughput and latency are
measured in separate passes. Median of 5 runs:

| Throughput | p50 | p99 | p99.9 |
|---:|---:|---:|---:|
| 47.6 M events/s | 37 ns | 94 ns | 177 ns |

12th Gen Intel Core i5-1235U laptop, GCC 6.3.0, `-O3 -std=c++14`. Latencies include about 16 ns of timer cost.

## Limitations

- One thread, one instrument, no networking or persistence.
- Prices must fit in a 4096-tick band. A wider one needs a third bitmap level.
- The order flow is synthetic. Some cancels target orders that have already traded.
- A slot's generation wraps after about 4 billion reuses, after which a very old ID could match again.
