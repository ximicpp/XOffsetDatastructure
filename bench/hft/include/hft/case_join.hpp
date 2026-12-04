// HFT demo, case "join" (claim B): a client joins in the middle of the
// window. The server applies the updates before the join point (not
// measured), then
//   snapshot  the server turns its state into bytes (the server's stall)
//   ready     the client turns the bytes into a state it can update, with its
//             instrument -> book index (and, for the pool, its order index)
//   rest      the client applies every update after the join point
// The client's final digest must equal the state case's digest. The server
// state stays alive while the client gets ready, as in two processes: the
// client cannot reuse the memory the server frees.
//
// --repeat N (default 1) takes the snapshot and gets ready N times. The first
// time ("cold") writes into fresh memory on both ends, as a process that has
// never held the state does: its first touch of each page is part of the
// cost. The others ("warm") write into the same objects again: the wire
// string, and the client state, which held a state of this size before (a
// client that pre-allocates and pre-faults its memory at start-up, as
// trading processes do); their median and 99th percentile are reported.
// The encoding formats then decode into std::vectors that already have the
// capacity, which favours them: a real client's warm state would differ in
// shape from the snapshot.
//
// Formats (server state -> bytes -> client state):
//   xo             XBuffer<State> -> save_verified_into (the default emission:
//                  the image, or the compact wire once an eighth of it is
//                  dead bytes) -> XReceiver<XLink::from_server>::reload into
//                  the client's XBuffer<State> (XCheck::admit, the link's
//                  default: trusted)
//   xo_compact     the same with save_compact_into (always the compact wire)
//   xo_verified    save_compact_into -> reload<XCheck::full>
//   cista          cista state -> serialize -> copy + deserialize mode::CAST (trusted)
//   cista_checked  same, deserialize mode::DEEP_CHECK
//   pool           pool -> array copy (pool.hpp) -> array copy + rebuild the order index
//   xo_pool_*      the pool's layout in one XBuffer (xpool.hpp; the forms of
//                  case state) -> save_compact_into -> reload (admit); the
//                  index comes with the snapshot, except for xo_pool_ext,
//                  whose client rebuilds it as the pool's does
//   xo_pool_*_verified  the same with reload<XCheck::full> (a checkpoint read
//                  back from a file, the trading scorecard)
//   zpp            std state -> zpp_bits -> std state
//   fb             std state -> FlatBuffers -> std state (no Verifier: trusted)
//   fb_verified    same, Verifier first
//   sbe            std state -> SBE Snapshot (no bounds checks: trusted) -> std state
// The encoding formats keep the std model on both ends, the form they decode
// into; the in-place formats keep their own state on both ends.
//
// --order-index 1 (the trading scorecard): ready means the client can find a
// resting order by its number, as its feed handler must to apply the
// exchange's cancels and executions, which name the order only. The nested
// models (xo, cista, the encoding formats) have no order index in their
// state, so their ready then also builds a process-local one from the
// snapshot (order number -> book, side, price, in the pool's IdIndex) and
// reports it as the rebuild; the pool and xo_pool_ext rebuild theirs anyway,
// and the other xo_pool forms receive theirs with the snapshot. Off by
// default (the tables before 2026-12-04 were taken without it).
#pragma once
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

#include "hft/apply.hpp"
#include "hft/args.hpp"
#include "hft/case_hot.hpp"
#include "hft/case_state.hpp"
#include "hft/itch.hpp"
#include "hft/measure.hpp"
#include "hft/model.hpp"
#include "hft/pool.hpp"
#if __has_include(<zpp_bits.h>)
#include <zpp_bits.h>
#define HFT_WITH_ZPP 1
#endif
#if __has_include("hft_generated.h")
#include "hft_generated.h"
#define HFT_WITH_FB 1
#endif
#if HFT_WITH_SBE
#include "hft_sbe/Snapshot.h"
#endif

namespace hft {

struct Join {
    std::string ir;
    int repeat = 1;
    // The first repetition (fresh memory on both ends) and the rest phase.
    Region snapshot{"snapshot_cold", &ir}, ready{"ready_cold", &ir}, rest{"rest", &ir};
    std::vector<double> warm_snapshot_ns, warm_ready_ns;  // repetitions 2..repeat
    std::vector<double> rebuild_ns;  // the part of each ready that rebuilds an order index (first: cold)
    std::size_t at = 0;  // first update the client applies
    std::size_t bytes = 0;
    std::uint64_t digest = 0;
    bool order_index = false;  // --order-index: nested clients build an order index to be ready

    // `take` writes the snapshot, `ready` gets the client ready from it.
    template <class Take, class Ready>
    void snapshot_and_ready(Take&& take, Ready&& ready) {
        snapshot.time(take);
        this->ready.time(ready);
        for (int r = 1; r < repeat; ++r) {
            Region s{"snapshot", &ir}, d{"ready", &ir};
            s.time(take);
            d.time(ready);
            warm_snapshot_ns.push_back(s.ns);
            warm_ready_ns.push_back(d.ns);
        }
    }
};

template <class F>
void apply_range(const Feed& feed, std::size_t from, std::size_t to, F&& apply) {
    const Update* u = feed.updates.data();
    for (std::size_t i = from; i < to; ++i) apply(u[i]);
}

inline double since_ns(std::chrono::steady_clock::time_point t0) {
    return double(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - t0).count());
}

// A nested client's order index (--order-index): order number -> where the
// order rests (book, side, price), what the feed handler needs to turn a
// cancel or an execution into an update of the book. The pool's IdIndex maps
// the number to an entry of `locs`; both keep their capacity between
// repetitions, as a client's memory does.
struct NestedOrderIndex {
    struct Loc {
        std::int64_t price;
        std::uint32_t book;
        std::uint32_t side;
    };
    IdIndex ids{1 << 18};
    std::vector<Loc> locs;

    template <class S>
    void rebuild(const S& s) {
        ids.clear();
        locs.clear();
        for (std::size_t bi = 0; bi < s.books.size(); ++bi) {
            const auto& b = s.books[bi];
            for (int side = 0; side < 2; ++side) {
                const auto& lv = side == 0 ? b.bids : b.asks;
                for (std::size_t li = 0; li < lv.size(); ++li) {
                    const auto& L = lv[li];
                    for (std::size_t k = 0; k < L.orders.size(); ++k) {
                        ids.insert(L.orders[k].order_id) = std::uint32_t(locs.size());
                        locs.push_back(Loc{L.price, std::uint32_t(bi), std::uint32_t(side)});
                    }
                }
            }
        }
    }
    // Times the rebuild into j.rebuild_ns when the join asks for it.
    template <class S>
    void ready(const S& s, Join& j) {
        if (!j.order_index) return;
        const auto t0 = std::chrono::steady_clock::now();
        rebuild(s);
        j.rebuild_ns.push_back(since_ns(t0));
    }
};

// The in-place XBuffer state: an XBuffer<State> on each end, the client's
// received through its link's XReceiver.
template <XCheck Check, bool Compact>
void join_xo(const Feed& feed, const std::vector<std::uint32_t>& books, Join& j) {
    std::string wire;
    auto server = XBuffer<State>::create(std::size_t(16) << 20, state_capacity());
    Applier<State> sap;
    if (!server.edit([&](State& s) {
            init_state(s, feed.symbol, books);
            sap.index(s);
            apply_range(feed, 0, j.at, [&](const Update& u) { sap.apply(s, u); });
        }))
        std::abort();
    XReceiver<XLink::from_server> rx(state_capacity());
    XBuffer<State> client;  // no storage: the first reload gives it fresh memory
    Applier<State> ap;
    NestedOrderIndex oix;
    j.snapshot_and_ready([&] {
                             if constexpr (Compact) server.save_compact_into(wire);
                             else server.save_verified_into(wire);
                         },
                         [&] {
                             if (!rx.reload<Check>(client, wire)) std::abort();
                             client.read([&](const State& c) {
                                 ap.index(c);
                                 oix.ready(c, j);
                             });
                         });
    j.bytes = wire.size();
    j.rest.time([&] {
        if (!client.edit([&](State& c) {
                apply_range(feed, j.at, feed.updates.size(), [&](const Update& u) { ap.apply(c, u); });
            }))
            std::abort();
    });
    client.read([&](const State& c) { j.digest = digest_state(c); });
}

#if HFT_WITH_CISTA
template <cista::mode Mode>
void join_cista(const Feed& feed, const std::vector<std::uint32_t>& books, Join& j) {
    std::vector<std::uint8_t> wire;
    cm::State s{};
    {
        init_state(s, feed.symbol, books);
        Applier<cm::State> ap;
        ap.index(s);
        apply_range(feed, 0, j.at, [&](const Update& u) { ap.apply(s, u); });
    }
    // The client copies the bytes into a buffer it owns and deserializes there.
    std::vector<std::uint8_t> held;
    cm::State* c = nullptr;
    Applier<cm::State> ap;
    NestedOrderIndex oix;
    j.snapshot_and_ready([&] { wire = cista::serialize<Mode>(s); },
                         [&] {
                             held.assign(wire.begin(), wire.end());
                             c = cista::deserialize<cm::State, Mode>(held);
                             ap.index(*c);
                             oix.ready(*c, j);
                         });
    j.bytes = wire.size();
    j.rest.time([&] { apply_range(feed, j.at, feed.updates.size(), [&](const Update& u) { ap.apply(*c, u); }); });
    j.digest = digest_state(*c);
}
#endif

// The pool's layout in one XBuffer: the client gets the pools and, unless the
// index is outside (ExtIx), the order index with them. Check: the reload's
// tier (admit, or full for a checkpoint read back from a file).
template <class S, class Ix, XCheck Check = XCheck::admit>
void join_xpool(const Feed& feed, const std::vector<std::uint32_t>& books, Join& j, std::size_t slots) {
    std::string wire;
    auto server = XBuffer<S>::create(std::size_t(64) << 20, state_capacity());
    XPoolApplier<S, Ix> sap;
    if (!server.edit([&](S& s) {
            sap.init(s, feed.symbol, books, slots);
            apply_range(feed, 0, j.at, [&](const Update& u) { sap.apply(s, u); });
        }))
        std::abort();
    XReceiver<XLink::from_server> rx(state_capacity());
    XBuffer<S> client;
    XPoolApplier<S, Ix> ap;
    j.snapshot_and_ready([&] { server.save_compact_into(wire); },
                         [&] {
                             if (!rx.reload<Check>(client, wire)) std::abort();
                             client.read([&](const S& c) {
                                 ap.index(c);
                                 const auto t0 = std::chrono::steady_clock::now();
                                 ap.ix.rebuild(c);
                                 j.rebuild_ns.push_back(since_ns(t0));
                             });
                         });
    j.bytes = wire.size();
    j.rest.time([&] {
        if (!client.edit([&](S& c) {
                apply_range(feed, j.at, feed.updates.size(), [&](const Update& u) { ap.apply(c, u); });
            }))
            std::abort();
    });
    client.read([&](const S& c) { j.digest = digest_xpool(c); });
}

inline void join_pool(const Feed& feed, const std::vector<std::uint32_t>& books, Join& j) {
    std::string wire;
    PoolState p;
    {
        p.init(feed.symbol, books, kPoolOrders, kPoolLevels);
        apply_range(feed, 0, j.at, [&](const Update& u) { p.apply(u); });
    }
    PoolState c;
    j.snapshot_and_ready([&] { p.snapshot(wire); },
                         [&] {
                             c.restore(wire, kPoolOrders, kPoolLevels, false);
                             const auto t0 = std::chrono::steady_clock::now();
                             c.index();
                             j.rebuild_ns.push_back(since_ns(t0));
                         });
    j.bytes = wire.size();
    j.rest.time([&] { apply_range(feed, j.at, feed.updates.size(), [&](const Update& u) { c.apply(u); }); });
    j.digest = c.digest();
}

// The encoding formats: std state on both ends, `encode(state, bytes)` and
// `decode(bytes, state)`.
template <class Encode, class Decode>
void join_std(const Feed& feed, const std::vector<std::uint32_t>& books, Join& j, Encode&& encode, Decode&& decode) {
    std::vector<std::byte> wire;
    StdState s;
    {
        init_state(s, feed.symbol, books);
        Applier<StdState> ap;
        ap.index(s);
        apply_range(feed, 0, j.at, [&](const Update& u) { ap.apply(s, u); });
    }
    StdState c;
    Applier<StdState> ap;
    NestedOrderIndex oix;
    j.snapshot_and_ready([&] { encode(s, wire); },
                         [&] {
                             decode(std::span<const std::byte>(wire), c);
                             ap.index(c);
                             oix.ready(c, j);
                         });
    j.bytes = wire.size();
    j.rest.time([&] { apply_range(feed, j.at, feed.updates.size(), [&](const Update& u) { ap.apply(c, u); }); });
    j.digest = digest_state(c);
}

#if HFT_WITH_FB
// The schema declares Order and Row field for field (hft.fbs).
static_assert(sizeof(fb::Order) == sizeof(Order) && alignof(fb::Order) == alignof(Order));
static_assert(sizeof(fb::Row) == sizeof(Row) && alignof(fb::Row) == alignof(Row));

// Order and Row go in and out as whole struct arrays (same layout), the
// fastest way FlatBuffers offers.
inline void fb_encode(const StdState& s, std::vector<std::byte>& out, flatbuffers::FlatBufferBuilder& fbb) {
    fbb.Clear();
    std::vector<flatbuffers::Offset<fb::Book>> bks;
    std::vector<flatbuffers::Offset<fb::Level>> lv[2];
    for (const StdBook& b : s.books) {
        flatbuffers::Offset<flatbuffers::Vector<flatbuffers::Offset<fb::Level>>> side[2];
        int k = 0;
        for (const auto* levels : {&b.bids, &b.asks}) {
            lv[k].clear();
            for (const StdLevel& L : *levels) {
                const auto os = fbb.CreateVectorOfStructs(reinterpret_cast<const fb::Order*>(L.orders.data()), L.orders.size());
                lv[k].push_back(fb::CreateLevel(fbb, L.price, L.qty, L.count, os));
            }
            side[k] = fbb.CreateVector(lv[k]);
            ++k;
        }
        bks.push_back(fb::CreateBook(fbb, b.instrument, b.symbol, side[0], side[1]));
    }
    const auto bv = fbb.CreateVector(bks);
    const auto rv = fbb.CreateVectorOfStructs(reinterpret_cast<const fb::Row*>(s.rows.data()), s.rows.size());
    fbb.Finish(fb::CreateState(fbb, s.seq, bv, rv));
    const auto* p = reinterpret_cast<const std::byte*>(fbb.GetBufferPointer());
    out.assign(p, p + fbb.GetSize());
}

template <bool Verified>
inline void fb_decode(std::span<const std::byte> in, StdState& c) {
    if constexpr (Verified) {
        flatbuffers::Verifier v(reinterpret_cast<const std::uint8_t*>(in.data()), in.size());
        if (!fb::VerifyStateBuffer(v)) std::abort();
    }
    const fb::State* st = fb::GetState(in.data());
    c.seq = st->seq();
    const auto* rows = st->rows();
    c.rows.assign(reinterpret_cast<const Row*>(rows->data()), reinterpret_cast<const Row*>(rows->data()) + rows->size());
    const auto* bks = st->books();
    c.books.resize(bks->size());
    for (flatbuffers::uoffset_t i = 0; i < bks->size(); ++i) {
        const fb::Book* b = bks->Get(i);
        StdBook& cb = c.books[i];
        cb.instrument = b->instrument();
        cb.symbol = b->symbol();
        std::vector<StdLevel>* out[2] = {&cb.bids, &cb.asks};
        const flatbuffers::Vector<flatbuffers::Offset<fb::Level>>* in_lv[2] = {b->bids(), b->asks()};
        for (int k = 0; k < 2; ++k) {
            out[k]->resize(in_lv[k]->size());
            for (flatbuffers::uoffset_t l = 0; l < in_lv[k]->size(); ++l) {
                const fb::Level* L = in_lv[k]->Get(l);
                StdLevel& cl = (*out[k])[l];
                cl.price = L->price();
                cl.qty = L->qty();
                cl.count = L->count();
                const auto* os = L->orders();
                const auto* o = reinterpret_cast<const Order*>(os->data());
                cl.orders.assign(o, o + os->size());
            }
        }
    }
}
#endif

#if HFT_WITH_SBE
inline void sbe_encode(const StdState& s, std::vector<std::byte>& out) {
    using Snap = hft_sbe::Snapshot;
    std::size_t levels = 0, orders = 0;
    for (const StdBook& b : s.books)
        for (const auto* lv : {&b.bids, &b.asks}) {
            levels += lv->size();
            for (const StdLevel& L : *lv) orders += L.orders.size();
        }
    const std::size_t gh = hft_sbe::GroupSizeEncoding::encodedLength();
    const std::size_t cap = hft_sbe::MessageHeader::encodedLength() + Snap::sbeBlockLength() + 2 * gh +
                            s.rows.size() * Snap::Rows::sbeBlockLength() +
                            s.books.size() * (Snap::Books::sbeBlockLength() + 2 * gh) +
                            levels * (Snap::Books::Bids::sbeBlockLength() + gh) +
                            orders * Snap::Books::Bids::Orders::sbeBlockLength();
    auto fits = [](std::size_t n) {
        if (n > 0xFFFE) std::abort();  // SBE's uint16 group count
        return std::uint16_t(n);
    };
    out.resize(cap);
    Snap snap;
    snap.wrapAndApplyHeader(reinterpret_cast<char*>(out.data()), 0, cap).seq(s.seq);
    auto& rows = snap.rowsCount(fits(s.rows.size()));
    for (const Row& r : s.rows)
        rows.next()
            .symbol(r.symbol)
            .instrument(r.instrument)
            .liveOrders(r.live_orders)
            .liveShares(r.live_shares)
            .bestBid(r.best_bid)
            .bestAsk(r.best_ask)
            .lastPrice(r.last_price)
            .volume(r.volume)
            .trades(r.trades)
            .adds(r.adds)
            .removes(r.removes)
            .high(r.high)
            .low(r.low)
            .lastTs(r.last_ts);
    auto& bks = snap.booksCount(fits(s.books.size()));
    for (const StdBook& b : s.books) {
        bks.next().instrument(b.instrument).symbol(b.symbol);
        auto put = [&](auto& g, const std::vector<StdLevel>& lv) {
            for (const StdLevel& L : lv) {
                g.next().price(L.price).qty(L.qty).orderCount(L.count);
                auto& os = g.ordersCount(fits(L.orders.size()));
                for (const Order& o : L.orders) os.next().orderId(o.order_id).ts(o.ts).price(o.price).qty(o.qty).side(o.side);
            }
        };
        put(bks.bidsCount(fits(b.bids.size())), b.bids);
        put(bks.asksCount(fits(b.asks.size())), b.asks);
    }
    out.resize(hft_sbe::MessageHeader::encodedLength() + snap.encodedLength());
}

inline void sbe_decode(std::span<const std::byte> in, StdState& c) {
    char* b = const_cast<char*>(reinterpret_cast<const char*>(in.data()));
    hft_sbe::MessageHeader hdr(b, in.size());
    hft_sbe::Snapshot snap;
    snap.wrapForDecode(b, hft_sbe::MessageHeader::encodedLength(), hdr.blockLength(), hdr.version(), in.size());
    c.seq = snap.seq();
    auto& rows = snap.rows();
    c.rows.resize(rows.count());
    for (Row& r : c.rows) {
        rows.next();
        r = Row{rows.symbol(), rows.instrument(), rows.liveOrders(), rows.liveShares(), rows.bestBid(), rows.bestAsk(),
                rows.lastPrice(), rows.volume(), rows.trades(), rows.adds(), rows.removes(), rows.high(), rows.low(),
                rows.lastTs()};
    }
    auto& bks = snap.books();
    c.books.resize(bks.count());
    for (StdBook& cb : c.books) {
        bks.next();
        cb.instrument = bks.instrument();
        cb.symbol = bks.symbol();
        auto get = [&](auto& g, std::vector<StdLevel>& lv) {
            lv.resize(g.count());
            for (StdLevel& L : lv) {
                g.next();
                L.price = g.price();
                L.qty = g.qty();
                L.count = g.orderCount();
                auto& os = g.orders();
                L.orders.resize(os.count());
                for (Order& o : L.orders) {
                    os.next();
                    o = Order{os.orderId(), os.ts(), os.price(), os.qty(), os.side(), 0, 0};
                }
            }
        };
        get(bks.bids(), cb.bids);
        get(bks.asks(), cb.asks);
    }
}
#endif

inline int run_join(const Args& a, const Feed& feed) {
    const std::string f = a.get("--format", "xo");
    const auto books = busiest_instruments(feed, std::size_t(a.num("--books", 64)));
    Join j;
    j.ir = a.get("--ir", "ready");
    j.repeat = std::max(1, int(a.num("--repeat", 1)));
    j.at = feed.seed_end + std::size_t(double(feed.updates.size() - feed.seed_end) * a.num("--at", 0.5));
    j.order_index = a.num("--order-index", 0) != 0;
    // xo_pool_<form>_verified: the form, reloaded with the full check.
    const std::string vsuffix = "_verified";
    const bool xverified = f.compare(0, 8, "xo_pool_") == 0 && f.size() > vsuffix.size() &&
                           f.compare(f.size() - vsuffix.size(), vsuffix.size(), vsuffix) == 0;
    XPoolKind xk;
    if (xpool_kind(xverified ? f.substr(0, f.size() - vsuffix.size()) : f, xk))
        with_xpool(xk, [&]<class S, class Ix>() {
            if (xverified) join_xpool<S, Ix, XCheck::full>(feed, books, j, xk.slots);
            else join_xpool<S, Ix>(feed, books, j, xk.slots);
        });
    else if (f == "xo") join_xo<XCheck::admit, false>(feed, books, j);
    else if (f == "xo_compact") join_xo<XCheck::admit, true>(feed, books, j);
    else if (f == "xo_verified") join_xo<XCheck::full, true>(feed, books, j);
    else if (f == "pool") join_pool(feed, books, j);
#if HFT_WITH_CISTA
    else if (f == "cista") join_cista<cista::mode::CAST>(feed, books, j);
    else if (f == "cista_checked") join_cista<cista::mode::DEEP_CHECK>(feed, books, j);
#endif
#if HFT_WITH_ZPP
    else if (f == "zpp")
        join_std(
            feed, books, j,
            [](const StdState& s, std::vector<std::byte>& out) {
                out.clear();
                zpp::bits::out o(out);
                if (zpp::bits::failure(o(s))) std::abort();
            },
            [](std::span<const std::byte> in, StdState& c) {
                zpp::bits::in i(in);
                if (zpp::bits::failure(i(c))) std::abort();
            });
#endif
#if HFT_WITH_FB
    else if (f == "fb" || f == "fb_verified") {
        flatbuffers::FlatBufferBuilder fbb(std::size_t(1) << 24);
        auto enc = [&](const StdState& s, std::vector<std::byte>& out) { fb_encode(s, out, fbb); };
        if (f == "fb") join_std(feed, books, j, enc, fb_decode<false>);
        else join_std(feed, books, j, enc, fb_decode<true>);
    }
#endif
#if HFT_WITH_SBE
    else if (f == "sbe") join_std(feed, books, j, sbe_encode, sbe_decode);
#endif
    else {
        std::fprintf(stderr, "unknown format %s\n", f.c_str());
        return 2;
    }
    std::vector<double> warm_join;  // snapshot + ready of each warm repetition
    for (std::size_t i = 0; i < j.warm_ready_ns.size(); ++i) warm_join.push_back(j.warm_snapshot_ns[i] + j.warm_ready_ns[i]);
    const auto q = [](const std::vector<double>& v, double p) { return sample_quantile(v, p); };
    std::vector<double> warm_rebuild(j.rebuild_ns.size() > 1 ? j.rebuild_ns.begin() + 1 : j.rebuild_ns.end(), j.rebuild_ns.end());
    std::string samples, ready_samples;
    for (double v : warm_join) samples += (samples.empty() ? "" : ",") + std::to_string(std::llround(v));
    for (double v : j.warm_ready_ns) ready_samples += (ready_samples.empty() ? "" : ",") + std::to_string(std::llround(v));
    std::printf("{\"case\":\"join\",\"format\":\"%s\",\"order_index\":%s,\"at\":%zu,\"rest_updates\":%zu,\"bytes\":%zu,\"repeat\":%d,"
                "\"snapshot_ns\":%.0f,\"ready_ns\":%.0f,\"warm_snapshot_p50_ns\":%.0f,\"warm_snapshot_p99_ns\":%.0f,"
                "\"warm_ready_p50_ns\":%.0f,\"warm_ready_p99_ns\":%.0f,\"warm_join_p50_ns\":%.0f,\"warm_join_p99_ns\":%.0f,"
                "\"rebuild_ns\":%.0f,\"warm_rebuild_p50_ns\":%.0f,"
                "\"rest_ns_per_update\":%.2f,\"digest\":\"%016llx\",\"warm_join_ns\":[%s],\"warm_ready_ns\":[%s]}\n",
                f.c_str(), j.order_index ? "true" : "false", j.at, feed.updates.size() - j.at, j.bytes, j.repeat, j.snapshot.ns, j.ready.ns,
                q(j.warm_snapshot_ns, 0.5), q(j.warm_snapshot_ns, 0.99), q(j.warm_ready_ns, 0.5), q(j.warm_ready_ns, 0.99),
                q(warm_join, 0.5), q(warm_join, 0.99), j.rebuild_ns.empty() ? 0.0 : j.rebuild_ns[0], q(warm_rebuild, 0.5),
                j.rest.ns / double(feed.updates.size() - j.at),
                (unsigned long long)j.digest, samples.c_str(), ready_samples.c_str());
    return 0;
}

}  // namespace hft
