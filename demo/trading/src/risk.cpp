// td_risk: a late joiner that keeps a live copy of the shard state (README
// section 2).
//
// It joins mid-session: it subscribes to the replica (a primary refuses: the
// primary only changes the state and serves its replica), gets a key delta of
// the replica's shared stream and from then on the same deltas as every other
// subscriber, applied to its own buffer. It reads its copy in place: the
// resting notional of each book's bids and asks, checked against a limit.
// When its replica takes over (and refuses it), it subscribes to the next
// replica. At the session's end it compares its state's digest with the one
// the replica forwards.
#include "td/book.hpp"
#include "td/link.hpp"
#include "xbuffer_receiver.hpp"

#include <cstdio>

using namespace td;

int main(int argc, char** argv) {
    const Args args(argc, argv);
    const std::string me = args.str("name", "risk");
    const std::uint64_t limit = args.num("limit", 2000000000);  // resting notional per book side, in ticks x shares
    StatsFile stats(args.str("stats"));
    std::vector<std::pair<std::string, std::uint16_t>> nodes;
    {
        std::string list = args.str("nodes", "127.0.0.1:7401,127.0.0.1:7402") + ",";
        for (std::size_t at = 0, comma; (comma = list.find(',', at)) != std::string::npos; at = comma + 1) {
            std::string host;
            std::uint16_t port;
            if (parse_host_port(list.substr(at, comma - at), host, port)) nodes.emplace_back(host, port);
        }
    }
    install_signals();

    XReceiver<XLink::server_peer> rx(state_capacity());
    XBuffer<ShardState> view;
    XDeltaCursor cursor;
    Conn up;
    bool ready = false;
    std::size_t next_node = 0;
    std::uint64_t retry_ns = 0, joins = 0, deltas = 0, delta_bytes = 0, breaches = 0, joined_ns = 0;
    std::uint64_t lost_ns = 0, max_gap_ns = 0, next_report = 0, first_join_seq = 0;
    std::string end_check = "none";
    Samples apply_us, lag_us;

    auto report = [&](bool force) {
        const std::uint64_t now = now_ns();
        if (!force && now < next_report) return;
        next_report = now + 1000000000u;
        view.read([&](const ShardState& s) {
            std::uint64_t worst = 0;
            std::uint32_t worst_book = 0;
            for (std::uint32_t b = 0; b < s.books.size(); ++b) {
                std::uint64_t bid = 0, ask = 0;
                for (const Level& L : s.books[b].bids) bid += std::uint64_t(L.price) * L.qty;
                for (const Level& L : s.books[b].asks) ask += std::uint64_t(L.price) * L.qty;
                if (bid > limit || ask > limit) ++breaches;
                if ((std::max)(bid, ask) > worst) worst = (std::max)(bid, ask), worst_book = b;
            }
            std::printf("risk: seq %llu, %u orders resting; largest side %.4s %.1fM (limit %.1fM)\n",
                        static_cast<unsigned long long>(s.seq), s.orders.size(),
                        worst_book < s.quotes.size() ? s.quotes[worst_book].symbol : "?", double(worst) / 1e6,
                        double(limit) / 1e6);
        });
        std::fflush(stdout);
    };

    for (;;) {
        if (term_requested()) break;
        const std::uint64_t now = now_ns();
        if (!up.open() && now >= retry_ns && !nodes.empty()) {
            const auto& [host, port] = nodes[next_node++ % nodes.size()];
            up.fd = connect_tcp(host, port);
            if (up.fd >= 0) {
                up.max_frame = std::size_t(64) << 20;
                send_hello<ShardState>(up, Role::subscriber, 0, 0, me);
            } else {
                retry_ns = now + 50000000u;
            }
        }
        PollSet ps;
        ps.add(up.fd, up.want_write());
        if (!ps.wait(100)) return 1;
        if (up.open() && ps.readable(0)) {
            const bool alive = up.read_some();
            bool ended = false;
            up.frames([&](std::uint8_t type, std::span<const std::byte> body) {
                if (type == f_ack) {
                    LinkAck a;
                    std::string why;
                    if (!read_ack<ShardState>(body, a, why)) {
                        std::printf("risk: %s\n", why.c_str());
                        up.close();
                        return false;
                    }
                    std::printf("risk: subscribed to replica %s at seq %llu\n", name_of(a.name).c_str(),
                                static_cast<unsigned long long>(a.seq));
                    std::fflush(stdout);
                    return true;
                }
                if (type == f_delta) {
                    DeltaHead dh;
                    if (!read_head(body, dh)) return false;
                    const std::uint64_t t0 = now_ns();
                    if (dh.key) cursor.clear();
                    const XStatus r = rx.apply_delta(view, after_head<DeltaHead>(body), cursor);
                    if (!r) {
                        std::printf("risk: delta refused (%s): joining again\n", r.error().message.c_str());
                        up.close();
                        ready = false;
                        return false;
                    }
                    const std::uint64_t t1 = now_ns();
                    apply_us.add(double(t1 - t0) / 1000.0);
                    if (!dh.key && dh.sent_ns) lag_us.add(double(t1 - dh.sent_ns) / 1000.0);
                    ++deltas;
                    delta_bytes += body.size();
                    if (dh.key) {
                        ++joins;
                        if (lost_ns) max_gap_ns = (std::max)(max_gap_ns, t1 - lost_ns);
                        lost_ns = 0;
                        ready = true;
                        joined_ns = t1;
                        if (joins == 1) first_join_seq = dh.seq;
                        std::printf("risk: JOINED (join %llu) at seq %llu: key delta of %zu bytes applied in %.2f ms\n",
                                    static_cast<unsigned long long>(joins), static_cast<unsigned long long>(dh.seq),
                                    body.size(), double(t1 - t0) / 1e6);
                        std::fflush(stdout);
                    }
                    report(false);
                    return true;
                }
                if (type == f_end) {
                    End e;
                    if (!read_head(body, e)) return false;
                    const std::uint64_t d = view.read([](const ShardState& s) { return digest(s); });
                    end_check = d == e.digest ? "ok" : "MISMATCH";
                    std::printf("risk: END at seq %llu: digest %s the replica's\n",
                                static_cast<unsigned long long>(e.seq), d == e.digest ? "equals" : "DIFFERS FROM");
                    std::fflush(stdout);
                    ended = true;
                    return false;
                }
                if (type == f_refuse) {
                    std::printf("risk: %.*s\n", int(body.size()), reinterpret_cast<const char*>(body.data()));
                    std::fflush(stdout);
                }
                up.close();
                return false;
            });
            if (ended) break;
            if (up.open() && (!alive || up.bad)) up.close();
            if (!up.open()) {
                if (ready) lost_ns = now_ns();
                ready = false;
                retry_ns = now_ns() + 50000000u;
            }
        }
        if (up.open() && !up.flush()) up.close();
    }
    (void)joined_ns;
    if (ready || end_check != "none") report(true);
    stats.put("schema", std::uint64_t(kSchemaVersion));
    stats.put("joins", joins);
    stats.put("first_join_seq", first_join_seq);
    stats.put("deltas", deltas);
    stats.put("delta_bytes", delta_bytes);
    stats.put("apply_us_p50", apply_us.percentile(0.5));
    stats.put("apply_us_p99", apply_us.percentile(0.99));
    stats.put("lag_us_p50", lag_us.percentile(0.5));
    stats.put("lag_us_p99", lag_us.percentile(0.99));
    stats.put("max_gap_ms", double(max_gap_ns) / 1e6);
    stats.put("breaches", breaches);
    stats.put("end_check", end_check);
    stats.write();
    return end_check == "MISMATCH" ? 1 : 0;
}
