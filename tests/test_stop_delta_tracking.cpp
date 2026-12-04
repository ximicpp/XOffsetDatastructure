// XBuffer<T>::stop_delta_tracking() (experimental; docs/USER_GUIDE.md
// section 4.3): a buffer that sent touched_only deltas drops its touch log,
// and its updates record nothing again, as in a buffer that never sent one.
//
//   deltas:  a source with an order pool, an XIdIndex and a growing vector
//            sends touched_only deltas to a copy baseline and a touches
//            baseline; after the call each baseline's next delta is the one
//            of a lost touch (the touches baseline's a key delta, the copy
//            baseline's a comparison of the whole payload), both replicas
//            equal the source, and the next deltas are touched_only ones
//            again (a new log);
//   no log:  after the call, index inserts and erases, a vector that grows
//            and moves, touch() and touch_set() leave the buffer without a
//            log (XIdIndex finds no owner to touch); the call is repeatable
//            and a no-op on a buffer that never had a log or has no storage;
//   ir:      `test_stop_delta_tracking ir never|stopped|logged` runs only the
//            updates of a buffer that never sent a delta, one that sent
//            deltas and then stopped, or one that still tracks, for
//            callgrind: the inclusive instructions of run_updates are the
//            same for never and stopped (valgrind --tool=callgrind
//            --toggle-collect='*run_updates*' ./test_stop_delta_tracking ir
//            stopped).
#include "../xbuffer.hpp"
#include "../xbuffer_receiver.hpp"

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <string>

namespace xo = xbuffer;

namespace sdt_test {
struct Order {
    std::uint64_t id;  // 0: a free slot
    std::uint32_t qty;
    std::uint32_t next_free;
};
struct Book {
    std::uint64_t seq;
    xo::XVector<Order> pool;
    xo::XIdIndex index;               // id -> position in pool
    xo::XVector<std::uint64_t> tail;  // grows, and moves past its capacity
};
} // namespace sdt_test
XBUFFER_RECORD(sdt_test::Order, id, qty, next_free)
XBUFFER_RECORD(sdt_test::Book, seq, pool, index, tail)
XBUFFER_REGISTER_SCHEMA_NAME(sdt_test::Book, "test.stop_delta_tracking.Book")

namespace {
using sdt_test::Book;
using sdt_test::Order;
using Ix = xo::XIdIndex;

constexpr std::uint32_t kSlots = 4096;

void need(bool ok, const std::string& what) {
    if (ok) return;
    std::cerr << "test_stop_delta_tracking: FAILED: " << what << "\n";
    std::exit(1);
}

std::string payload_of(const xo::XBuffer<Book>& b) {
    const auto* sm = b.raw().arena();
    return std::string(static_cast<const char*>(b.raw().get_address()), static_cast<std::size_t>(sm->used_end));
}

auto key_of(const Book& b) {
    return [&b](std::uint32_t pos) { return pos < b.pool.size() ? b.pool[pos].id : Ix::no_id; };
}

// Whether the buffer keeps a touch log: the owner XIdIndex touches through.
bool has_log(xo::XBuffer<Book>& b) {
    return b.read([](const Book& s) { return xo::detail::DeltaAccess::touch_owner(&s.index) != nullptr; });
}

xo::XBuffer<Book> make_book() {
    auto b = xo::XBuffer<Book>::create(std::size_t(1) << 20, xo::maximum_capacity(std::size_t(64) << 20)
                                                                .with_growth(xo::XGrowPolicy::Automatic));
    need(bool(b.edit([](Book& s) {
             s.pool.reserve(kSlots);
             s.index.reserve(kSlots, key_of(s));
             s.tail.reserve(4);
             for (std::uint32_t i = 0; i < kSlots / 2; ++i) {
                 s.pool.push_back(Order{1000 + i, 100, 0});
                 need(s.index.try_insert(1000 + i, i, key_of(s)), "fill: insert");
             }
         })),
         "fill");
    return b;
}

// One round of a primary's updates: an order leaves (erased from the index,
// its slot freed), a new one takes the slot, a quantity changes, the tail
// grows; everything changed is touched. Deterministic in `round`.
void update_round(xo::XBuffer<Book>& b, std::uint32_t round) {
    need(bool(b.edit([&](Book& s) {
             const std::uint32_t pos = (round * 2654435761u) % (kSlots / 2);
             const std::uint64_t old_id = s.pool[pos].id;
             need(s.index.erase(old_id, key_of(s), [pos](std::uint32_t p, std::uint64_t) { return p == pos; }) == pos,
                  "update: erase");
             const std::uint64_t new_id = 1'000'000 + round;
             s.pool[pos] = Order{new_id, 100 + round % 7, 0};
             b.touch(s.pool[pos]);
             need(s.index.try_insert(new_id, pos, key_of(s)), "update: insert");
             b.touch_set(s.pool[(pos + 1) % (kSlots / 2)].qty, 200 + round % 11);
             s.seq += 1;
             b.touch(s.seq);
             s.tail.push_back(round);
             b.touch(s.tail);
         })),
         "update");
}

XBUFFER_DETAIL_NOINLINE void run_updates(xo::XBuffer<Book>& b, std::uint32_t from, std::uint32_t rounds) {
    for (std::uint32_t r = from; r < from + rounds; ++r) update_round(b, r);
}

struct Replica {
    xo::XBuffer<Book> state;
    xo::XDeltaCursor cursor;
};

xo::XDeltaStats send(xo::XBuffer<Book>& src, xo::XDeltaBaseline& base, Replica& rep, const std::string& at) {
    static xo::XReceiver<xo::XLink::server_peer> rx(xo::maximum_capacity(std::size_t(64) << 20));
    xo::XDeltaOptions o;
    o.touched_only = true;
    std::string d;
    const xo::XDeltaStats st = src.save_delta_into(d, base, o);
    if (!d.empty()) {
        const xo::XStatus r = rx.apply_delta(rep.state, d, rep.cursor);
        need(bool(r), at + ": delta rejected: " + (r ? std::string() : r.error().message));
    }
    need(payload_of(rep.state) == payload_of(src), at + ": the replica differs from the source");
    return st;
}

void deltas_case() {
    std::printf("deltas\n");
    auto src = make_book();
    xo::XDeltaBaseline copy_base;
    xo::XDeltaBaseline touches_base(xo::XDeltaRecord::touches);
    Replica copy_rep, touches_rep;
    need(send(src, copy_base, copy_rep, "copy key").key, "copy: first delta is a key delta");
    need(send(src, touches_base, touches_rep, "touches key").key, "touches: first delta is a key delta");
    std::uint32_t round = 0;
    for (int period = 0; period < 8; ++period) {
        run_updates(src, round, 5);
        round += 5;
        const auto c = send(src, copy_base, copy_rep, "copy period " + std::to_string(period));
        const auto t = send(src, touches_base, touches_rep, "touches period " + std::to_string(period));
        need(!c.key && !t.key, "tracked periods: no key delta");
    }
    need(has_log(src), "a buffer that sent touched_only deltas keeps a log");

    src.stop_delta_tracking();
    need(!has_log(src), "stop_delta_tracking drops the log");
    run_updates(src, round, 40);  // index inserts and erases, the tail grows past its capacity
    round += 40;
    need(!has_log(src), "updates after the call make no log");
    src.stop_delta_tracking();  // repeatable

    // The baselines that paired with the dropped log: a lost touch.
    const std::uint64_t used = src.raw().arena()->used_end;
    const auto c = send(src, copy_base, copy_rep, "copy after stop");
    need(!c.key && c.compared_bytes + 64 >= used - 32, "copy baseline after stop: the whole payload compared");
    const auto t = send(src, touches_base, touches_rep, "touches after stop");
    need(t.key, "touches baseline after stop: a key delta");
    need(has_log(src), "the next pairing starts a new log");
    for (int period = 0; period < 4; ++period) {
        run_updates(src, round, 5);
        round += 5;
        const auto c2 = send(src, copy_base, copy_rep, "copy new log " + std::to_string(period));
        const auto t2 = send(src, touches_base, touches_rep, "touches new log " + std::to_string(period));
        need(!c2.key && !t2.key && c2.compared_bytes < used / 4, "new log: touched_only deltas again");
    }
    std::printf("  copy baseline after the call: %llu of %llu bytes compared; touches baseline: key delta\n",
                static_cast<unsigned long long>(c.compared_bytes), static_cast<unsigned long long>(used));
}

void no_log_case() {
    std::printf("no log\n");
    auto never = make_book();
    never.stop_delta_tracking();  // never had a log: a no-op
    run_updates(never, 0, 10);
    need(!has_log(never), "a buffer that never sent a delta has no log");
    xo::XBuffer<Book> none;
    none.stop_delta_tracking();  // no storage
    auto moved = std::move(never);
    never.stop_delta_tracking();  // moved from
    need(!has_log(moved), "moved: no log");
    std::printf("  no-op without a log and without storage\n");
}

// The ir mode: one buffer's updates, for callgrind.
int ir_mode(const std::string& which) {
    auto b = make_book();
    if (which == "stopped" || which == "logged") {
        xo::XDeltaBaseline base;
        Replica rep;
        (void)send(b, base, rep, "ir key");
        // Touches as in the measured rounds, so that the log has grown
        // (not through run_updates: callgrind counts only the measured call).
        for (std::uint32_t r = 0; r < 64; ++r) update_round(b, r);
        (void)send(b, base, rep, "ir period");
        if (which == "stopped") b.stop_delta_tracking();
    } else if (which == "never") {
        for (std::uint32_t r = 0; r < 64; ++r) update_round(b, r);
    } else {
        std::cerr << "ir mode: never, stopped or logged\n";
        return 2;
    }
    need(has_log(b) == (which == "logged"), "ir: the log as the mode says");
    run_updates(b, 64, 200);
    std::printf("ir %s: 200 rounds\n", which.c_str());
    return 0;
}

}  // namespace

int main(int argc, char** argv) {
    if (argc > 2 && std::string(argv[1]) == "ir") return ir_mode(argv[2]);
    std::printf("test_stop_delta_tracking\n");
    deltas_case();
    no_log_case();
    std::printf("all passed\n");
    return 0;
}
