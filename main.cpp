// Single-threaded matching engine for one instrument.
//
//   g++ -O3 -std=c++14 main.cpp -o engine
//   ./engine          run the self-tests, then the benchmark
//   ./engine test     self-tests only
//   ./engine bench    benchmark only
//
// Sections: 1. engine   2. order-flow generator   3. self-tests   4. benchmark

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <vector>

#if defined(__x86_64__) || defined(__i386__)
#include <cpuid.h>
#define HAS_TSC 1
#endif

// ============================================================================
// 1. ENGINE
// ============================================================================

enum Side : uint8_t { BUY = 0, SELL = 1 };
enum class Type : uint8_t { LIMIT, IOC, MARKET };  // IOC = trade what you can now, drop the rest

constexpr uint32_t TICKS = 4096;       // prices are ticks 0..4095 inside the day's price band
constexpr uint32_t NONE = 0xFFFFFFFF;  // "no order" / "no price"

struct Trade {
    uint64_t makerRef;  // the order that was waiting in the book
    uint64_t takerRef;  // the order that arrived and hit it
    uint32_t tick;      // always the maker's price
    uint32_t qty;
};

// The set of price levels that hold orders, one bit per level.
// 4096 levels = 64 words of 64 bits, and one more word says which of those 64 are
// non-zero. Finding the lowest used level is therefore two count-trailing-zeros.
class LevelSet {
    uint64_t summary_ = 0;
    uint64_t words_[64] = {};

public:
    void insert(uint32_t i) {
        words_[i / 64] |= 1ull << (i % 64);
        summary_ |= 1ull << (i / 64);
    }
    void erase(uint32_t i) {
        words_[i / 64] &= ~(1ull << (i % 64));
        if (words_[i / 64] == 0) summary_ &= ~(1ull << (i / 64));
    }
    uint32_t lowest() const {
        if (summary_ == 0) return NONE;
        const uint32_t w = __builtin_ctzll(summary_);
        return w * 64 + __builtin_ctzll(words_[w]);
    }
};

// OnTrade is any callable taking a const Trade&. As a template parameter it can be inlined.
template <class OnTrade>
class MatchingEngine {
    // A resting order. 32 bytes, so two fit in a cache line.
    struct Slot {
        uint64_t ref;         // the client's own reference, reported in trades
        uint32_t qty;
        uint32_t prev, next;  // neighbours in the queue, as slot numbers
        uint32_t generation;  // goes up each time the slot is freed
        uint16_t rank;        // which level it is queued at
        Side side;
    };
    struct Level {
        uint32_t head = NONE, tail = NONE;  // oldest and newest order
        uint64_t volume = 0;
    };
    // Levels are stored by rank, where rank 0 is the best possible price for that side:
    // asks use the tick itself, bids use it mirrored. "Best price" is then the lowest rank
    // on both sides, so one matching loop serves buys and sells.
    struct HalfBook {
        std::vector<Level> levels = std::vector<Level>(TICKS);
        LevelSet used;
    };

    HalfBook half_[2];
    std::vector<Slot> slots_;
    uint32_t freeHead_;  // first free slot; free slots are chained through `next`
    uint32_t open_ = 0;
    OnTrade onTrade_;

    // The mapping is its own inverse, so it also converts a rank back to a tick.
    static uint32_t rankOf(Side side, uint32_t tick) { return side == SELL ? tick : TICKS - 1 - tick; }

    // An order ID is (generation << 32 | slot). Cancel goes straight to the slot with no
    // hash lookup, and an ID whose order is gone no longer matches the slot's generation.
    static uint64_t makeId(uint32_t slot, uint32_t generation) { return uint64_t(generation) << 32 | slot; }

    uint32_t find(uint64_t id) const {
        const uint32_t slot = uint32_t(id);
        return slot < slots_.size() && slots_[slot].generation == uint32_t(id >> 32) ? slot : NONE;
    }

    uint64_t rest(uint64_t ref, Side side, uint32_t rank, uint32_t qty) {
        const uint32_t s = freeHead_;
        Slot& slot = slots_[s];
        freeHead_ = slot.next;
        ++open_;

        HalfBook& half = half_[side];
        Level& level = half.levels[rank];
        slot.ref = ref;
        slot.qty = qty;
        slot.prev = level.tail;
        slot.next = NONE;
        slot.rank = uint16_t(rank);
        slot.side = side;

        if (level.tail == NONE) {
            level.head = s;
            half.used.insert(rank);
        } else {
            slots_[level.tail].next = s;
        }
        level.tail = s;
        level.volume += qty;
        return makeId(s, slot.generation);
    }

    // Takes an order out of its queue and frees the slot. The caller has already
    // subtracted the order's remaining quantity from the level volume.
    void unlink(uint32_t s) {
        Slot& slot = slots_[s];
        HalfBook& half = half_[slot.side];
        Level& level = half.levels[slot.rank];

        (slot.prev == NONE ? level.head : slots_[slot.prev].next) = slot.next;
        (slot.next == NONE ? level.tail : slots_[slot.next].prev) = slot.prev;
        if (level.head == NONE) half.used.erase(slot.rank);

        ++slot.generation;  // every ID handed out for this order is now stale
        slot.next = freeHead_;
        freeHead_ = s;
        --open_;
    }

    // Trades against the other side while its best rank is <= worstRank. Returns what is left.
    uint32_t match(uint64_t ref, Side makerSide, uint32_t worstRank, uint32_t qty) {
        HalfBook& half = half_[makerSide];
        while (qty > 0) {
            const uint32_t rank = half.used.lowest();
            if (rank == NONE || rank > worstRank) break;
            Level& level = half.levels[rank];
            const uint32_t tick = rankOf(makerSide, rank);

            while (qty > 0 && level.head != NONE) {
                const uint32_t s = level.head;
                Slot& maker = slots_[s];
                const uint32_t traded = std::min(qty, maker.qty);
                qty -= traded;
                maker.qty -= traded;
                level.volume -= traded;
                onTrade_(Trade{maker.ref, ref, tick, traded});
                if (maker.qty == 0) unlink(s);
            }
        }
        return qty;
    }

public:
    struct Result {
        bool accepted;
        uint32_t filled;
        uint64_t id;  // 0 when nothing was left resting
    };

    // All memory is allocated here. Nothing below allocates.
    explicit MatchingEngine(uint32_t maxOpenOrders, OnTrade onTrade = OnTrade())
        : slots_(maxOpenOrders), freeHead_(maxOpenOrders ? 0 : NONE), onTrade_(onTrade) {
        for (uint32_t i = 0; i < maxOpenOrders; ++i) {
            slots_[i].generation = 1;  // so that 0 is never a valid ID
            slots_[i].next = i + 1 < maxOpenOrders ? i + 1 : NONE;
        }
    }

    Result submit(uint64_t ref, Side side, Type type, uint32_t tick, uint32_t qty) {
        const bool priced = type != Type::MARKET;
        // A limit order is refused up front when the book is full. Matching first and then
        // failing to rest the remainder would leave the client with half an order.
        if (qty == 0 || (priced && tick >= TICKS) || (type == Type::LIMIT && freeHead_ == NONE))
            return Result{false, 0, 0};

        const Side makerSide = side == BUY ? SELL : BUY;
        const uint32_t worstRank = priced ? rankOf(makerSide, tick) : TICKS - 1;
        const uint32_t left = match(ref, makerSide, worstRank, qty);
        const bool rests = left > 0 && type == Type::LIMIT;
        return Result{true, qty - left, rests ? this->rest(ref, side, rankOf(side, tick), left) : 0};
    }

    bool cancel(uint64_t id) {
        const uint32_t s = find(id);
        if (s == NONE) return false;
        half_[slots_[s].side].levels[slots_[s].rank].volume -= slots_[s].qty;
        unlink(s);
        return true;
    }

    // Shrinks an order. It keeps its place in the queue, because it only gives up size.
    bool reduce(uint64_t id, uint32_t by) {
        const uint32_t s = find(id);
        if (s == NONE) return false;
        if (by >= slots_[s].qty) return cancel(id);
        slots_[s].qty -= by;
        half_[slots_[s].side].levels[slots_[s].rank].volume -= by;
        return true;
    }

    uint32_t best(Side side) const {
        const uint32_t rank = half_[side].used.lowest();
        return rank == NONE ? NONE : rankOf(side, rank);
    }
    uint64_t volume(Side side, uint32_t tick) const { return half_[side].levels[rankOf(side, tick)].volume; }
    uint32_t openOrders() const { return open_; }
};

// ============================================================================
// 2. ORDER-FLOW GENERATOR
// ============================================================================

// SplitMix64: a few lines, and the same numbers on every compiler and platform.
struct Random {
    uint64_t state;
    uint64_t next() {
        uint64_t z = (state += 0x9E3779B97F4A7C15ull);
        z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ull;
        z = (z ^ (z >> 27)) * 0x94D049BB133111EBull;
        return z ^ (z >> 31);
    }
    uint32_t below(uint32_t n) { return uint32_t(next() % n); }
};

enum class Action : uint8_t { SUBMIT, CANCEL, REDUCE };

struct Event {
    Action action;
    Type type;
    Side side;
    uint32_t tick;
    uint32_t qty;
    uint32_t target;  // CANCEL/REDUCE: position in the stream of the order it refers to
};

// Mid price follows a random walk. Of all events: 50% limit, 5% IOC, 3% market, 37% cancel,
// 5% reduce. Limit prices sit mostly just behind the mid, and some cross it and trade.
std::vector<Event> makeFlow(uint32_t count, uint64_t seed, uint32_t depth = 20) {
    Random rng{seed};
    std::vector<Event> flow;
    flow.reserve(count);
    std::vector<uint32_t> limits;  // stream positions of limit orders so far
    int mid = TICKS / 2;

    for (uint32_t i = 0; i < count; ++i) {
        if (rng.below(50) == 0) mid += rng.below(2) ? 1 : -1;
        mid = std::max(500, std::min(int(TICKS) - 500, mid));

        Event e{};
        const uint32_t roll = rng.below(100);
        if (roll < 42 && !limits.empty()) {
            e.action = roll < 37 ? Action::CANCEL : Action::REDUCE;
            // One of the last 1000 limit orders. It may already have traded, as in real life.
            const uint32_t back = rng.below(uint32_t(std::min<size_t>(limits.size(), 1000)));
            e.target = limits[limits.size() - 1 - back];
            e.qty = 1 + rng.below(50);
        } else {
            e.action = Action::SUBMIT;
            e.type = roll < 47 ? Type::IOC : roll < 50 ? Type::MARKET : Type::LIMIT;
            e.side = rng.below(2) ? BUY : SELL;
            // Smaller of two draws, so most orders are close to the mid. -3 lets some cross it.
            const int away = int(std::min(rng.below(depth), rng.below(depth))) - 3;
            e.tick = uint32_t(e.side == BUY ? mid - away : mid + away);
            e.qty = 1 + rng.below(200);
            if (e.type == Type::LIMIT) limits.push_back(i);
        }
        flow.push_back(e);
    }
    return flow;
}

// Plays one event. `ids` remembers the ID each stream position was given.
template <class Engine>
inline void play(Engine& engine, const Event& e, uint32_t position, std::vector<uint64_t>& ids) {
    switch (e.action) {
        case Action::SUBMIT: ids[position] = engine.submit(position, e.side, e.type, e.tick, e.qty).id; break;
        case Action::CANCEL: engine.cancel(ids[e.target]); break;
        case Action::REDUCE: engine.reduce(ids[e.target], e.qty); break;
    }
}

// ============================================================================
// 3. SELF-TESTS
// ============================================================================

int checks = 0, failures = 0;
#define CHECK(cond)                                                          \
    do {                                                                     \
        ++checks;                                                            \
        if (!(cond)) {                                                       \
            ++failures;                                                      \
            std::printf("  FAILED line %d: %s\n", __LINE__, #cond);          \
        }                                                                    \
    } while (0)

struct Recorder {
    std::vector<Trade>* out;
    void operator()(const Trade& t) const { out->push_back(t); }
};
using TestEngine = MatchingEngine<Recorder>;

bool same(const std::vector<Trade>& a, const std::vector<Trade>& b) {
    return a.size() == b.size() && std::equal(a.begin(), a.end(), b.begin(), [](const Trade& x, const Trade& y) {
               return x.makerRef == y.makerRef && x.takerRef == y.takerRef && x.tick == y.tick && x.qty == y.qty;
           });
}

// The slowest and most obvious order book: one list in arrival order, scanned in full
// for every match. It exists only to check the real engine's answers.
struct SimpleBook {
    struct Order { uint64_t ref; Side side; uint32_t tick, qty; };
    std::vector<Order> orders;
    std::vector<Trade> trades;

    int bestIndex(Side side) const {
        int best = -1;
        for (int i = 0; i < int(orders.size()); ++i) {
            if (orders[i].side != side) continue;
            if (best < 0 || (side == BUY ? orders[i].tick > orders[best].tick : orders[i].tick < orders[best].tick))
                best = i;
        }
        return best;
    }
    void submit(uint64_t ref, Side side, Type type, uint32_t tick, uint32_t qty) {
        while (qty > 0) {
            const int i = bestIndex(side == BUY ? SELL : BUY);
            if (i < 0) break;
            Order& o = orders[i];
            if (type != Type::MARKET && (side == BUY ? o.tick > tick : o.tick < tick)) break;
            const uint32_t traded = std::min(qty, o.qty);
            trades.push_back(Trade{o.ref, ref, o.tick, traded});
            qty -= traded;
            o.qty -= traded;
            if (o.qty == 0) orders.erase(orders.begin() + i);
        }
        if (qty > 0 && type == Type::LIMIT) orders.push_back(Order{ref, side, tick, qty});
    }
    void reduce(uint64_t ref, uint32_t by) {
        for (size_t i = 0; i < orders.size(); ++i) {
            if (orders[i].ref != ref) continue;
            if (by >= orders[i].qty) orders.erase(orders.begin() + i);
            else orders[i].qty -= by;
            return;
        }
    }
    uint32_t best(Side side) const { const int i = bestIndex(side); return i < 0 ? NONE : orders[i].tick; }
    uint64_t volume(Side side, uint32_t tick) const {
        uint64_t v = 0;
        for (const Order& o : orders) if (o.side == side && o.tick == tick) v += o.qty;
        return v;
    }
};

void testPriority() {
    std::vector<Trade> t;
    TestEngine e(16, Recorder{&t});
    e.submit(1, SELL, Type::LIMIT, 102, 10);
    e.submit(2, SELL, Type::LIMIT, 101, 10);
    e.submit(3, SELL, Type::LIMIT, 101, 10);
    const auto r = e.submit(4, BUY, Type::LIMIT, 102, 25);
    CHECK(same(t, {{2, 4, 101, 10}, {3, 4, 101, 10}, {1, 4, 102, 5}}));  // price first, then time
    CHECK(r.accepted && r.filled == 25 && r.id == 0);
    CHECK(e.volume(SELL, 102) == 5);
}

void testPartialFillKeepsPlace() {
    std::vector<Trade> t;
    TestEngine e(16, Recorder{&t});
    e.submit(1, BUY, Type::LIMIT, 100, 10);
    e.submit(2, BUY, Type::LIMIT, 100, 10);
    e.submit(3, SELL, Type::LIMIT, 100, 4);
    e.submit(4, SELL, Type::LIMIT, 100, 8);
    CHECK(same(t, {{1, 3, 100, 4}, {1, 4, 100, 6}, {2, 4, 100, 2}}));
}

void testRemainderRests() {
    std::vector<Trade> t;
    TestEngine e(16, Recorder{&t});
    e.submit(1, SELL, Type::LIMIT, 100, 10);
    const auto r = e.submit(2, BUY, Type::LIMIT, 100, 25);
    CHECK(r.filled == 10 && r.id != 0);
    CHECK(e.best(SELL) == NONE);
    CHECK(e.best(BUY) == 100 && e.volume(BUY, 100) == 15);
}

void testCancel() {
    std::vector<Trade> t;
    TestEngine e(16, Recorder{&t});
    uint64_t id[6];
    for (uint32_t i = 1; i <= 5; ++i) id[i] = e.submit(i, BUY, Type::LIMIT, 100, 10).id;
    CHECK(e.cancel(id[1]) && e.cancel(id[3]) && e.cancel(id[5]));  // head, middle, tail
    CHECK(!e.cancel(id[3]));                                      // second cancel does nothing
    CHECK(!e.cancel(0) && !e.cancel(~0ull));                      // IDs that never existed
    e.submit(6, BUY, Type::LIMIT, 100, 10);
    e.submit(7, SELL, Type::MARKET, 0, 30);
    CHECK(same(t, {{2, 7, 100, 10}, {4, 7, 100, 10}, {6, 7, 100, 10}}));
}

void testStaleIdCannotTouchReusedSlot() {
    std::vector<Trade> t;
    TestEngine e(1, Recorder{&t});  // one slot, so it must be reused
    const uint64_t first = e.submit(1, BUY, Type::LIMIT, 100, 10).id;
    e.submit(2, SELL, Type::MARKET, 0, 10);
    const uint64_t second = e.submit(3, BUY, Type::LIMIT, 100, 10).id;
    CHECK(first != second);
    CHECK(!e.cancel(first) && !e.reduce(first, 1));
    CHECK(e.openOrders() == 1 && e.volume(BUY, 100) == 10);
}

void testMarketAndIocNeverRest() {
    std::vector<Trade> t;
    TestEngine e(16, Recorder{&t});
    e.submit(1, SELL, Type::LIMIT, 100, 10);
    e.submit(2, SELL, Type::LIMIT, 200, 10);
    CHECK(e.submit(3, BUY, Type::IOC, 150, 15).filled == 10);    // stops at its price
    CHECK(e.submit(4, BUY, Type::MARKET, 0, 50).filled == 10);   // takes all there is
    CHECK(e.submit(5, BUY, Type::MARKET, 0, 50).filled == 0);    // empty book
    CHECK(e.openOrders() == 0 && e.best(BUY) == NONE);
}

void testEmptyLevelsDisappear() {
    std::vector<Trade> t;
    TestEngine e(16, Recorder{&t});
    const uint64_t id = e.submit(1, BUY, Type::LIMIT, 100, 10).id;
    e.submit(2, BUY, Type::LIMIT, 90, 10);
    e.cancel(id);
    CHECK(e.best(BUY) == 90);
    e.submit(3, SELL, Type::MARKET, 0, 10);
    CHECK(e.best(BUY) == NONE);
    e.submit(4, BUY, Type::LIMIT, 100, 7);
    CHECK(e.best(BUY) == 100 && e.volume(BUY, 100) == 7);
}

void testReduce() {
    std::vector<Trade> t;
    TestEngine e(16, Recorder{&t});
    const uint64_t a = e.submit(1, BUY, Type::LIMIT, 100, 10).id;
    const uint64_t b = e.submit(2, BUY, Type::LIMIT, 100, 10).id;
    CHECK(e.reduce(a, 4) && e.volume(BUY, 100) == 16);
    e.submit(3, SELL, Type::MARKET, 0, 8);
    CHECK(same(t, {{1, 3, 100, 6}, {2, 3, 100, 2}}));  // order 1 is still first
    CHECK(e.reduce(b, 999) && e.openOrders() == 0);    // reducing to nothing cancels
}

void testRejects() {
    std::vector<Trade> t;
    TestEngine e(1, Recorder{&t});
    CHECK(!e.submit(1, BUY, Type::LIMIT, 100, 0).accepted);
    CHECK(!e.submit(2, BUY, Type::LIMIT, TICKS, 1).accepted);
    CHECK(e.submit(3, BUY, Type::LIMIT, 0, 1).accepted);           // edges of the price band work
    CHECK(!e.submit(4, SELL, Type::LIMIT, TICKS - 1, 1).accepted);  // book full
    CHECK(e.submit(5, SELL, Type::IOC, 0, 1).filled == 1);
    CHECK(e.submit(6, SELL, Type::LIMIT, TICKS - 1, 1).accepted && e.best(SELL) == TICKS - 1);
}

// Plays random flow into both books and compares trades and state after every event.
void testAgainstSimpleBook() {
    size_t trades = 0;
    for (uint64_t seed = 1; seed <= 25; ++seed) {
        const auto flow = makeFlow(4000, seed, 8);
        std::vector<Trade> t;
        TestEngine e(4000, Recorder{&t});
        SimpleBook s;
        std::vector<uint64_t> ids(flow.size());
        bool ok = true;
        for (uint32_t i = 0; i < flow.size() && ok; ++i) {
            const Event& ev = flow[i];
            t.clear();
            s.trades.clear();
            play(e, ev, i, ids);
            if (ev.action == Action::SUBMIT) s.submit(i, ev.side, ev.type, ev.tick, ev.qty);
            else s.reduce(ev.target, ev.action == Action::CANCEL ? NONE : ev.qty);
            trades += t.size();
            ok = same(t, s.trades) && e.best(BUY) == s.best(BUY) && e.best(SELL) == s.best(SELL) &&
                 e.openOrders() == s.orders.size();
            if (!ok) std::printf("  seed %llu differs at event %u\n", (unsigned long long)seed, i);
        }
        for (uint32_t p = 0; p < TICKS && ok; ++p)
            ok = e.volume(BUY, p) == s.volume(BUY, p) && e.volume(SELL, p) == s.volume(SELL, p);
        CHECK(ok);
    }
    CHECK(trades > 10000);  // otherwise the comparison proves little
}

bool runTests() {
    testPriority();
    testPartialFillKeepsPlace();
    testRemainderRests();
    testCancel();
    testStaleIdCannotTouchReusedSlot();
    testMarketAndIocNeverRest();
    testEmptyLevelsDisappear();
    testReduce();
    testRejects();
    testAgainstSimpleBook();
    std::printf("Self-tests: 10 tests, %d checks, %d failed\n\n", checks, failures);
    return failures == 0;
}

// ============================================================================
// 4. BENCHMARK
// ============================================================================

inline uint64_t ticksNow() {
#ifdef HAS_TSC
    uint32_t lo, hi;
    // lfence makes the CPU finish earlier work before the counter is read
    __asm__ __volatile__("lfence\n\trdtsc\n\tlfence" : "=a"(lo), "=d"(hi) : : "memory");
    return uint64_t(hi) << 32 | lo;
#else
    return uint64_t(std::chrono::steady_clock::now().time_since_epoch().count());
#endif
}

double nanosPerTick() {
    using Clock = std::chrono::steady_clock;
    const auto c0 = Clock::now();
    const uint64_t t0 = ticksNow();
    while (Clock::now() - c0 < std::chrono::milliseconds(200)) {}
    const uint64_t t1 = ticksNow();
    return std::chrono::duration<double, std::nano>(Clock::now() - c0).count() / double(t1 - t0);
}

void printMachine() {
#ifdef HAS_TSC
    unsigned r[12] = {};
    for (unsigned i = 0; i < 3; ++i) __get_cpuid(0x80000002u + i, r + 4 * i, r + 4 * i + 1, r + 4 * i + 2, r + 4 * i + 3);
    char name[49] = {};
    std::memcpy(name, r, 48);
    std::printf("CPU:      %s\n", name);
#endif
    std::printf("Compiler: %s\n", __VERSION__);
#ifndef __OPTIMIZE__
    std::printf("WARNING:  built without optimization, so use -O3 for real numbers\n");
#endif
}

struct Tally {
    uint64_t* trades;
    void operator()(const Trade&) const { ++*trades; }
};

double median(std::vector<double> v) {
    std::sort(v.begin(), v.end());
    return v[v.size() / 2];
}

void runBenchmark() {
    const uint32_t EVENTS = 1000000, RUNS = 5, MAX_OPEN = 1 << 18;
    const auto flow = makeFlow(EVENTS, 2026);
    const double ns = nanosPerTick();
    std::vector<uint64_t> ids(EVENTS), samples(EVENTS);
    std::vector<double> rate, p50, p99, p999;
    uint64_t trades = 0;
    uint32_t open = 0;

    printMachine();
    std::printf("Flow:     %u events, median of %u runs\n\n", EVENTS, RUNS);
    std::printf("%-8s %12s %9s %9s %9s\n", "run", "M events/s", "p50 ns", "p99 ns", "p99.9 ns");

    for (uint32_t run = 1; run <= RUNS; ++run) {
        {   // Throughput: no timing inside the loop
            trades = 0;
            MatchingEngine<Tally> engine(MAX_OPEN, Tally{&trades});
            const auto t0 = std::chrono::steady_clock::now();
            for (uint32_t i = 0; i < EVENTS; ++i) play(engine, flow[i], i, ids);
            const std::chrono::duration<double> took = std::chrono::steady_clock::now() - t0;
            rate.push_back(EVENTS / took.count() / 1e6);
            open = engine.openOrders();
        }
        {   // Latency: a second pass that times every event
            MatchingEngine<Tally> engine(MAX_OPEN, Tally{&trades});
            trades = 0;
            for (uint32_t i = 0; i < EVENTS; ++i) {
                const uint64_t t0 = ticksNow();
                play(engine, flow[i], i, ids);
                samples[i] = ticksNow() - t0;
            }
            std::sort(samples.begin(), samples.end());
            p50.push_back(samples[EVENTS / 2] * ns);
            p99.push_back(samples[EVENTS / 100 * 99] * ns);
            p999.push_back(samples[EVENTS / 1000 * 999] * ns);
        }
        std::printf("%-8u %12.1f %9.0f %9.0f %9.0f\n", run, rate.back(), p50.back(), p99.back(), p999.back());
    }
    std::printf("%-8s %12.1f %9.0f %9.0f %9.0f\n\n", "median", median(rate), median(p50), median(p99), median(p999));

    for (uint64_t& s : samples) { const uint64_t t0 = ticksNow(); s = ticksNow() - t0; }
    std::sort(samples.begin(), samples.end());
    std::printf("Latencies include about %.0f ns of timer cost.\n", samples[EVENTS / 2] * ns);
    std::printf("Trades: %llu, still open at the end: %u\n", (unsigned long long)trades, open);
}

int main(int argc, char** argv) {
    const char* mode = argc > 1 ? argv[1] : "all";
    const bool all = !std::strcmp(mode, "all");
    if (!all && std::strcmp(mode, "test") && std::strcmp(mode, "bench")) {
        std::printf("usage: engine [test|bench]\n");
        return 2;
    }
    if ((all || !std::strcmp(mode, "test")) && !runTests()) return 1;
    if (all || !std::strcmp(mode, "bench")) runBenchmark();
    return 0;
}
