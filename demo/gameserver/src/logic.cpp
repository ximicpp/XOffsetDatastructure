// gs_logic: a logic node of the game server demo (demo/gameserver/README.md).
//
// Threads:
//   - the IO thread runs the poll loop: links from gateways, links to and
//     from the other logic nodes;
//   - N shard threads, each an actor with a mailbox. A shard owns its
//     entities (players with their cities, alliances): one TypedXBuffer per
//     entity, used by that thread only;
//   - one write-behind thread that saves dirty entities to Redis in batches.
//
// Every frame between threads and processes carries ids and bytes, never a
// reference into another thread's buffers.
//
// Commands follow the sequence rules of protocol.hpp: the shard keeps
// last_seq per loaded player, runs only commands from the gateway the player
// is bound to with seq > last_seq, and answers every command, with the ack
// flag on its last delta or with an l_result.
//
// Failures: when a gateway's link drops, its players are detached and, if no
// gateway binds them again within --detach-grace-ms, saved and unloaded. A
// login through another gateway takes the player over and the old gateway
// gets l_kick. --max-players caps the players loaded (l_login_fail(full)); a
// shard mailbox over --max-queue turns commands away with busy on the IO
// thread. Shard threads use the library's try_* entry points, and a job that
// throws anyway is logged, counted and dropped: the node keeps running.
// Links to the other nodes connect without blocking and back off.
#include "gs/admin.hpp"
#include "gs/auth.hpp"
#include "gs/game.hpp"
#include "gs/metrics.hpp"
#include "gs/net.hpp"
#include "gs/redis.hpp"
#include "xoffset_handshake.hpp"
#include "xoffset_receiver.hpp"

#include <atomic>
#include <condition_variable>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace gs {
namespace {

std::atomic<bool> g_stop{false};
void on_signal(int) { g_stop = true; }

struct Options {
    std::uint32_t node = 0;
    std::vector<std::string> nodes;  // host:port of every logic node, this one included
    std::uint32_t shards = 4;
    std::string redis = "127.0.0.1:6379";
    int flush_ms = 1000;  // how often dirty entities are saved
    std::uint16_t admin_port = 0;  // 0: no admin port
    NewPlayerProfile profile = NewPlayerProfile::minimal;
    int detach_grace_ms = 30000;      // a player whose gateway link dropped: unloaded after this
    std::uint64_t max_players = 0;    // players loaded on the node (0: no limit)
    std::size_t max_queue = 10000;    // jobs waiting in a shard's mailbox before commands get busy
    int join_timeout_ms = 2000;       // an alliance join not answered in time: retry_later
};

unsigned long long ull(std::uint64_t v) { return static_cast<unsigned long long>(v); }

// ---- Write-behind saves --------------------------------------------------------

// Shards hand finished saves here and go on; this thread writes them to
// Redis in one pipelined batch per round. A load first looks here, so a
// player who logs out and straight back in gets the save not yet written.
class Persister {
public:
    explicit Persister(const std::string& redis_addr) : addr_(redis_addr) {}

    bool start() {
        std::string host;
        std::uint16_t port = 0;
        if (!parse_host_port(addr_, host, port) || !redis_.connect(host, port)) return false;
        worker_ = std::thread([this] { run(); });
        return true;
    }
    void stop() {
        {
            std::lock_guard<std::mutex> lock(mutex_);
            stopping_ = true;
        }
        wake_.notify_one();
        if (worker_.joinable()) worker_.join();
    }
    void put(std::string key, std::string bytes) {
        {
            std::lock_guard<std::mutex> lock(mutex_);
            auto [it, fresh] = pending_.try_emplace(std::move(key));
            pending_bytes_ += bytes.size();
            pending_bytes_ -= it->second.size();
            it->second = std::move(bytes);
            backlog_entities.set(std::int64_t(pending_.size() + inflight_.size()));
            backlog_bytes.set(std::int64_t(pending_bytes_ + inflight_bytes_));
        }
        wake_.notify_one();
    }
    // The newest save not yet confirmed by Redis.
    std::optional<std::string> pending_get(const std::string& key) {
        std::lock_guard<std::mutex> lock(mutex_);
        if (auto it = pending_.find(key); it != pending_.end()) return it->second;
        if (auto it = inflight_.find(key); it != inflight_.end()) return it->second;
        return std::nullopt;
    }

    Counter writes, bytes, batches, failures;
    // Saves handed over and not yet confirmed by Redis.
    Gauge backlog_entities, backlog_bytes;

private:
    void run() {
        for (;;) {
            {
                std::unique_lock<std::mutex> lock(mutex_);
                wake_.wait(lock, [&] { return stopping_ || !pending_.empty(); });
                if (pending_.empty() && stopping_) return;
                inflight_.swap(pending_);
                inflight_bytes_ = pending_bytes_;
                pending_bytes_ = 0;
            }
            std::vector<std::pair<std::string, std::string>> batch(inflight_.begin(), inflight_.end());
            std::uint64_t n = 0;
            for (auto& [k, v] : batch) n += v.size();
            if (redis_.set_many(batch)) {
                writes.add(batch.size());
                bytes.add(n);
                batches.add();
            } else {
                failures.add();
                std::fprintf(stderr, "persister: redis write failed: %s\n", redis_.error().c_str());
            }
            std::lock_guard<std::mutex> lock(mutex_);
            inflight_.clear();
            inflight_bytes_ = 0;
            backlog_entities.set(std::int64_t(pending_.size()));
            backlog_bytes.set(std::int64_t(pending_bytes_));
        }
    }

    std::string addr_;
    Redis redis_;
    std::thread worker_;
    std::mutex mutex_;
    std::condition_variable wake_;
    std::map<std::string, std::string> pending_;
    std::map<std::string, std::string> inflight_;
    std::size_t pending_bytes_ = 0, inflight_bytes_ = 0;
    bool stopping_ = false;
};

class Node;

// ---- Shard: one thread, the only user of its entities ------------------------------

class Shard {
public:
    explicit Shard(Node& node) : node_(node) {}

    bool start();
    void stop() {
        {
            std::lock_guard<std::mutex> lock(mutex_);
            stopping_ = true;
        }
        wake_.notify_one();
        if (worker_.joinable()) worker_.join();
    }
    void post(std::function<void(Shard&)> job) {
        {
            std::lock_guard<std::mutex> lock(mutex_);
            jobs_.push_back(std::move(job));
            queue_depth.set(std::int64_t(jobs_.size()));
        }
        wake_.notify_one();
    }
    std::size_t backlog() const { return std::size_t(queue_depth.get()); }

    // ---- Jobs ----
    void login(std::uint64_t player_id, std::uint32_t gateway, std::uint8_t request_flags, std::uint32_t seq_floor);
    void logout(std::uint64_t player_id, std::uint32_t gateway);
    void resync(std::uint64_t player_id, std::uint32_t gateway);
    void command(std::uint64_t player_id, std::uint32_t gateway, std::uint32_t seq, const std::string& wire);
    void add_member(std::uint64_t alliance_id, std::uint64_t player_id, std::uint32_t reply_node);
    void joined(std::uint64_t player_id, std::uint64_t alliance_id);
    void migrate_out(std::uint64_t player_id, std::uint32_t to, std::uint32_t gateway);
    void migrate_in(std::uint64_t player_id, std::uint32_t gateway, std::uint32_t last_seq, bool dirty,
                    const std::string& player_wire, const std::string& city_wire);
    void gateway_lost(std::uint32_t gateway);

    std::atomic<std::uint64_t> players{0};
    // Read by the admin thread.
    Counter commands, deltas, delta_bytes;
    Gauge queue_depth;    // jobs waiting in the mailbox
    MaxGauge max_job_us;  // the longest job (or save round): how long the mailbox waited

private:
    struct OwnedPlayer {
        OwnedPlayer(TypedXBuffer<game::Player> p, TypedXBuffer<game::City> c)
            : player(std::move(p)), city(std::move(c)) {}
        TypedXBuffer<game::Player> player;
        TypedXBuffer<game::City> city;
        XDeltaBaseline player_base;  // what the client holds
        XDeltaBaseline city_base;
        std::uint32_t gateway = 0;   // the gateway the player is bound to: the only one whose commands run
        std::uint32_t last_seq = 0;  // the highest command seq handled
        bool dirty = false;
        std::uint64_t detached_us = 0;  // nonzero: its gateway's link dropped then
    };
    // An alliance join waiting for the alliance's answer (or its timeout).
    struct PendingJoin {
        std::uint32_t seq = 0;
        std::uint32_t gateway = 0;
        std::uint64_t deadline_us = 0;
    };

    static std::optional<OwnedPlayer> make_owned() {
        auto p = TypedXBuffer<game::Player>::try_create(1024, grow_to(kPlayerLimit));
        auto c = TypedXBuffer<game::City>::try_create(512, grow_to(kCityLimit));
        if (!p || !c) return std::nullopt;
        return OwnedPlayer(std::move(*p), std::move(*c));
    }

    void run();
    void run_job(const char* what, const std::function<void()>& f);
    void housekeeping();  // detached players past the grace period, joins past their timeout
    void unload(std::unordered_map<std::uint64_t, OwnedPlayer>::iterator it);
    void answer_join(OwnedPlayer& e, std::uint64_t player_id, bool changed);
    void boot_alliances();
    std::optional<std::string> load(const std::string& key, bool& failed);
    OwnedPlayer* find(std::uint64_t id) {
        auto it = players_.find(id);
        return it == players_.end() ? nullptr : &it->second;
    }
    void create(OwnedPlayer& e, std::uint64_t player_id);
    bool save(OwnedPlayer& e);
    void save_dirty();
    // Sends the deltas of both streams; with `ack`, the last one carries the
    // ack flag. False when neither changed.
    bool sync(OwnedPlayer& e, std::uint8_t flags = 0, bool ack = false);
    template <typename T>
    bool make_downlink(std::string& body, OwnedPlayer& e, TypedXBuffer<T>& buffer, XDeltaBaseline& base,
                       Stream s, std::uint8_t flags);
    void result(std::uint32_t gateway, std::uint64_t player_id, std::uint32_t seq, Result r);
    void login_fail(std::uint32_t gateway, std::uint64_t player_id, LoginFail why, std::uint32_t node = 0);
    bool refuse(const char* why);
    bool upgrade(OwnedPlayer& e, std::uint32_t building);
    bool rename(OwnedPlayer& e, std::string_view name);
    std::int32_t building_level(OwnedPlayer& e, game::Building b);

    Node& node_;
    std::thread worker_;
    std::mutex mutex_;
    std::condition_variable wake_;
    std::deque<std::function<void(Shard&)>> jobs_;
    bool stopping_ = false;

    // Used by this shard's thread only.
    Redis redis_;  // loads and directory writes
    std::unordered_map<std::uint64_t, OwnedPlayer> players_;
    std::unordered_map<std::uint64_t, TypedXBuffer<game::Alliance>> alliances_;
    std::unordered_set<std::uint64_t> dirty_alliances_;
    std::unordered_map<std::uint64_t, std::uint32_t> moved_;  // player -> node it migrated to
    std::unordered_map<std::uint64_t, PendingJoin> joins_;     // player -> its join in progress
    std::size_t detached_ = 0;                                 // players with detached_us set
    TypedXBuffer<game::ConfigTable> config_ = TypedXBuffer<game::ConfigTable>::create(512, grow_to(kConfigLimit));
    XReceiver<XLink::server_peer> peer_rx_{grow_to(kAllianceLimit)};                      // Redis, other nodes
    XReceiver<XLink::from_client> client_rx_{XBuffer::maximum_capacity(kCommandLimit)};  // client commands
    std::string out_;
};

// ---- Node: the IO thread and the links ------------------------------------------

class Node {
public:
    explicit Node(Options o) : opt_(std::move(o)), persister_(opt_.redis) {}

    int run();

    const Options& options() const { return opt_; }
    std::uint32_t id() const { return opt_.node; }
    std::uint32_t nodes() const { return std::uint32_t(opt_.nodes.size()); }
    Persister& persister() { return persister_; }
    const std::string& config_wire() const { return config_wire_; }

    Shard& shard_of(std::uint64_t entity_id) {
        return *shards_[std::size_t((entity_id / nodes()) % shards_.size())];
    }
    bool owns_alliance_shard(std::uint64_t alliance_id, const Shard* s) {
        return alliance_node(alliance_id, nodes()) == id() && &shard_of(alliance_id) == s;
    }

    // Any thread: queue a frame on a link; the IO thread writes it.
    void to_gateway(std::uint32_t gateway, std::uint8_t type, std::string body) {
        loop_.post([this, gateway, type, b = std::move(body)] {
            auto it = gateways_.find(gateway);
            Conn* c = it == gateways_.end() ? nullptr : loop_.find(it->second);
            if (c) loop_.send(*c, type, b);
            else dropped_downlinks.add();
        });
    }
    void to_node(std::uint32_t node, std::uint8_t type, std::string body) {
        loop_.post([this, node, type, b = std::move(body)] {
            Conn* c = peer_out_[node] ? loop_.find(peer_out_[node]) : nullptr;
            if (c) loop_.send(*c, type, b);
            else std::fprintf(stderr, "node %u: no link to node %u, frame %u dropped\n", id(), node, type);
        });
    }

    Counter commands, refused, deltas, delta_bytes, key_deltas, logins, creates, migrations_out, migrations_in,
        dropped_downlinks, unknowns, redirects, load_failures, rollbacks, kicks, full, busy, job_failures,
        save_failures, detached_unloads, join_timeouts, logouts;
    // Players loaded on all shards; a login takes a place before it loads
    // (--max-players).
    std::atomic<std::uint64_t> players_total{0};
    bool take_place() {
        if (opt_.max_players && players_total.fetch_add(1) >= opt_.max_players) {
            players_total.fetch_sub(1);
            return false;
        }
        if (!opt_.max_players) players_total.fetch_add(1);
        return true;
    }
    void give_place() { players_total.fetch_sub(1); }
    Counter results[kResultCodes];  // l_result frames, by code (acks travel on deltas)
    // Shard time per command: check, rules, in-place change, deltas written
    // and handed to the IO thread. Saves and the network are not in it.
    Counter command_ns;

private:
    struct Link {
        enum Kind { unknown, gateway, node } kind = unknown;
        std::uint32_t id = 0;
    };

    void on_frame(Conn& c, std::uint8_t type, std::string_view body);
    void connect_peers();
    void report();
    void publish();  // the loop thread's state, for the admin thread
    std::string metrics();

    Options opt_;
    Persister persister_;
    std::uint64_t incarnation_ = secure_random_u64();  // new at every start: gateways see a restart
    std::string config_wire_;
    std::vector<std::unique_ptr<Shard>> shards_;
    Loop loop_;
    std::unordered_map<std::uint32_t, std::uint64_t> gateways_;  // gateway id -> conn id
    std::vector<std::uint64_t> peer_out_;                        // node -> outgoing conn id (0: none)
    std::vector<bool> peer_verified_;
    std::vector<Backoff> peer_backoff_;
    std::vector<std::uint64_t> peer_started_us_;
    std::vector<std::unique_ptr<Link>> links_;
    std::uint64_t last_report_us_ = 0;
    std::uint64_t last_commands_ = 0;
    std::uint64_t last_deltas_ = 0;
    AdminServer admin_;
    Gauge gateways_up_;
    std::vector<std::unique_ptr<Gauge>> peer_up_;  // node -> 1 while the outgoing link is verified
};

// ---- Shard implementation ----------------------------------------------------------

bool Shard::start() {
    std::string host;
    std::uint16_t port = 0;
    if (!parse_host_port(node_.options().redis, host, port) || !redis_.connect(host, port)) return false;
    if (!peer_rx_.reload(config_, node_.config_wire())) return false;
    worker_ = std::thread([this] { run(); });
    post([](Shard& s) { s.boot_alliances(); });
    return true;
}

// A job that throws (it should not: the shard uses try_* entry points) is
// logged, counted and dropped; the shard goes on with the next one.
void Shard::run_job(const char* what, const std::function<void()>& f) {
    try {
        f();
    } catch (const std::exception& e) {
        node_.job_failures.add();
        std::fprintf(stderr, "node %u: %s failed: %s (dropped)\n", node_.id(), what, e.what());
    } catch (...) {
        node_.job_failures.add();
        std::fprintf(stderr, "node %u: %s failed (dropped)\n", node_.id(), what);
    }
}

void Shard::run() {
    const auto flush_every = std::chrono::milliseconds(node_.options().flush_ms);
    const auto check_every = std::chrono::milliseconds(100);
    auto next_flush = Clock::now() + flush_every;
    auto next_check = Clock::now() + check_every;
    for (;;) {
        std::function<void(Shard&)> job;
        {
            std::unique_lock<std::mutex> lock(mutex_);
            // Detached players and joins in progress need a look every 100 ms.
            const auto until = (detached_ || !joins_.empty()) ? std::min(next_flush, next_check) : next_flush;
            wake_.wait_until(lock, until, [&] { return stopping_ || !jobs_.empty(); });
            if (!jobs_.empty()) {
                job = std::move(jobs_.front());
                jobs_.pop_front();
                queue_depth.set(std::int64_t(jobs_.size()));
            } else if (stopping_) {
                break;
            }
        }
        if (job) {
            const std::uint64_t t0 = now_us();
            run_job("job", [&] { job(*this); });
            max_job_us.observe(now_us() - t0);
        }
        const auto now = Clock::now();
        if (now >= next_check) {
            run_job("housekeeping", [&] { housekeeping(); });
            next_check = now + check_every;
        }
        if (now >= next_flush) {
            const std::uint64_t t0 = now_us();
            run_job("save round", [&] { save_dirty(); });
            max_job_us.observe(now_us() - t0);
            next_flush = Clock::now() + flush_every;
        }
    }
    // Shutdown: every loaded entity goes to storage.
    run_job("shutdown save", [&] {
        for (auto& [id, e] : players_) save(e);
        save_dirty();
    });
}

void Shard::housekeeping() {
    const std::uint64_t now = now_us();
    if (detached_) {
        const std::uint64_t grace = std::uint64_t(node_.options().detach_grace_ms) * 1000;
        for (auto it = players_.begin(); it != players_.end();) {
            auto next = std::next(it);
            if (it->second.detached_us && now - it->second.detached_us > grace) {
                node_.detached_unloads.add();
                unload(it);
            }
            it = next;
        }
    }
    for (auto it = joins_.begin(); it != joins_.end();) {
        if (now < it->second.deadline_us) {
            ++it;
            continue;
        }
        // The alliance did not answer: not known to have run. A join again
        // converges (add_member is idempotent).
        node_.join_timeouts.add();
        result(it->second.gateway, it->first, it->second.seq, Result::retry_later);
        it = joins_.erase(it);
    }
}

// Saves the player and drops it from the shard.
void Shard::unload(std::unordered_map<std::uint64_t, OwnedPlayer>::iterator it) {
    save(it->second);
    if (it->second.detached_us) --detached_;
    joins_.erase(it->first);
    players_.erase(it);
    players = players_.size();
    node_.give_place();
}

// The gateway's link dropped: its players wait for a gateway to bind them
// again (a login), for the grace period.
void Shard::gateway_lost(std::uint32_t gateway) {
    const std::uint64_t now = now_us();
    for (auto& [id, e] : players_)
        if (e.gateway == gateway && !e.detached_us) {
            e.detached_us = now;
            ++detached_;
        }
}

std::optional<std::string> Shard::load(const std::string& key, bool& failed) {
    failed = false;
    if (auto p = node_.persister().pending_get(key)) return p;
    auto v = redis_.get(key);
    if (!v && !redis_.ok()) failed = true;
    return v;
}

void Shard::boot_alliances() {
    for (std::uint64_t aid = 1; aid <= kAllianceCount; ++aid) {
        if (!node_.owns_alliance_shard(aid, this)) continue;
        auto a = TypedXBuffer<game::Alliance>::create(1024, grow_to(kAllianceLimit));
        bool failed = false;
        if (auto saved = load(alliance_key(aid), failed); saved && peer_rx_.reload(a, *saved)) {
            alliances_.insert_or_assign(aid, std::move(a));
            continue;
        }
        auto r = a.root();
        r.alliance_id() = aid;
        r.name() = "Alliance " + std::to_string(aid);
        r.notice() = std::string("Welcome!");
        alliances_.insert_or_assign(aid, std::move(a));
        dirty_alliances_.insert(aid);
    }
}

void Shard::create(OwnedPlayer& e, std::uint64_t player_id) {
    {
        auto p = e.player.root();
        p.player_id() = player_id;
        p.city_id() = player_id;
        p.level() = 1;
        p.gold() = 300;
        p.food() = 500;
        p.name() = "p" + std::to_string(player_id);
    }
    e.player.edit(
        [](game::Player& p) {
            for (std::uint32_t hero = 1; hero <= 3; ++hero) {
                game::Hero& h = p.heroes.emplace_back();
                h.id = hero;
                h.level = 1;
                h.star = 1;
            }
            p.items.emplace(100u, std::int64_t{5});
        },
        256);
    if (node_.options().profile == NewPlayerProfile::slg) add_slg_profile(e.player);
    {
        auto c = e.city.root();
        c.city_id() = player_id;
        c.owner_id() = player_id;
        c.x() = std::int32_t(player_id % 1000);
        c.y() = std::int32_t((player_id / 1000) % 1000);
        c.level() = 1;
    }
    e.city.edit(
        [](game::City& c) {
            c.buildings.emplace(std::uint32_t(game::Building::town_hall), 1);
            c.buildings.emplace(std::uint32_t(game::Building::farm), 1);
        },
        64);
    e.dirty = true;
    node_.creates.add();
}

void Shard::login_fail(std::uint32_t gateway, std::uint64_t player_id, LoginFail why, std::uint32_t node) {
    std::string body;
    put_u64(body, player_id);
    put_u8(body, std::uint8_t(why));
    body.append(3, '\0');
    put_u32(body, node);
    node_.to_gateway(gateway, l_login_fail, std::move(body));
}

// The answer (l_login_ok) goes out before the key deltas, so the gateway
// tells the client it is in before the client's first delta.
void Shard::login(std::uint64_t player_id, std::uint32_t gateway, std::uint8_t request_flags, std::uint32_t seq_floor) {
    if (auto m = moved_.find(player_id); m != moved_.end()) {  // it went to another node
        node_.redirects.add();
        login_fail(gateway, player_id, LoginFail::redirect, m->second);
        return;
    }
    std::uint8_t flags = 0;
    OwnedPlayer* slot = find(player_id);
    if (slot) {  // already loaded: this session takes over
        if (slot->gateway != gateway) {  // through another gateway: the old one ends its session
            std::string body;
            put_u64(body, player_id);
            node_.kicks.add();
            node_.to_gateway(slot->gateway, l_kick, std::move(body));
            if (auto j = joins_.find(player_id); j != joins_.end()) {  // its answer would go to the old gateway
                result(j->second.gateway, player_id, j->second.seq, Result::retry_later);
                joins_.erase(j);
            }
        }
        slot->gateway = gateway;
        if (slot->detached_us) {
            slot->detached_us = 0;
            --detached_;
        }
        slot->player_base.reset();
        slot->city_base.reset();
    } else {
        if (!node_.take_place()) {
            node_.full.add();
            login_fail(gateway, player_id, LoginFail::full);
            return;
        }
        auto made = make_owned();
        if (!made) {  // no memory for the buffers: the node is full
            node_.give_place();
            node_.full.add();
            login_fail(gateway, player_id, LoginFail::full);
            return;
        }
        OwnedPlayer& e = *made;
        bool failed = false;
        auto pw = load(player_key(player_id), failed);
        if (failed) {
            std::fprintf(stderr, "node %u: load of %llu failed: %s\n", node_.id(), ull(player_id), redis_.error().c_str());
            node_.give_place();
            node_.load_failures.add();
            login_fail(gateway, player_id, LoginFail::storage_unavailable);
            return;
        }
        if (!pw) {
            create(e, player_id);
            flags |= login_created;
        } else {
            auto cw = load(city_key(player_id), failed);
            if (!cw || !peer_rx_.reload(e.player, *pw) || !peer_rx_.reload(e.city, *cw)) {
                std::fprintf(stderr, "node %u: save of %llu refused\n", node_.id(), ull(player_id));
                node_.give_place();
                node_.load_failures.add();
                login_fail(gateway, player_id, LoginFail::storage_unavailable);
                return;
            }
        }
        // Not held here: whatever the gateway forwarded without an answer may
        // or may not be in the save. last_seq starts at the gateway's floor,
        // so none of it runs now, and the client hears that it did not apply
        // (sequence rule 3).
        flags |= login_rolled_back;
        e.last_seq = seq_floor;
        if (request_flags & login_request_resume) node_.rollbacks.add();  // the client's state went back
        e.gateway = gateway;
        slot = &players_.insert_or_assign(player_id, std::move(e)).first->second;
        players = players_.size();
        node_.logins.add();
    }
    std::string ok;
    put_u64(ok, player_id);
    put_u32(ok, slot->last_seq);
    put_u8(ok, flags);
    ok.append(3, '\0');
    node_.to_gateway(gateway, l_login_ok, std::move(ok));
    sync(*slot, (flags & login_rolled_back) ? delta_rolled_back : 0);  // fresh baselines: key deltas
}

void Shard::logout(std::uint64_t player_id, std::uint32_t gateway) {
    auto it = players_.find(player_id);
    if (it == players_.end()) {
        moved_.erase(player_id);
        return;
    }
    if (it->second.gateway != gateway) return;  // another gateway holds the session now
    node_.logouts.add();
    unload(it);
}

void Shard::resync(std::uint64_t player_id, std::uint32_t gateway) {
    OwnedPlayer* e = find(player_id);
    if (!e || e->gateway != gateway) return;
    e->player_base.reset();
    e->city_base.reset();
    sync(*e);  // key deltas, with last_seq
}

bool Shard::save(OwnedPlayer& e) {
    if (e.player.relayout_advised()) (void)e.player.relayout();
    if (e.city.relayout_advised()) (void)e.city.relayout();
    const std::uint64_t id = e.player.read([](const game::Player& p) { return p.player_id; });
    std::string city;
    if (!e.player.try_save_verified_into(out_) || !e.city.try_save_verified_into(city)) {
        node_.save_failures.add();
        std::fprintf(stderr, "node %u: save of %llu failed\n", node_.id(), ull(id));
        return false;  // stays dirty: the next round tries again
    }
    node_.persister().put(player_key(id), out_);
    node_.persister().put(city_key(id), std::move(city));
    e.dirty = false;
    return true;
}

void Shard::save_dirty() {
    for (auto& [id, e] : players_)
        if (e.dirty) save(e);
    for (auto it = dirty_alliances_.begin(); it != dirty_alliances_.end();) {
        auto& a = alliances_.at(*it);
        if (a.relayout_advised()) (void)a.relayout();
        if (!a.try_save_verified_into(out_)) {
            node_.save_failures.add();
            ++it;
            continue;
        }
        node_.persister().put(alliance_key(*it), out_);
        it = dirty_alliances_.erase(it);
    }
}

// l_downlink: u64 player, u8 stream, u8 flags, u16 0, u32 last_seq, delta.
constexpr std::size_t kDownlinkFlags = 9;

template <typename T>
bool Shard::make_downlink(std::string& body, OwnedPlayer& e, TypedXBuffer<T>& buffer, XDeltaBaseline& base,
                          Stream s, std::uint8_t flags) {
    auto made = buffer.try_save_delta_into(out_, base);
    if (!made) {  // no delta: the next one is a key delta from scratch
        base.reset();
        return false;
    }
    const XDeltaStats st = *made;
    if (st.empty) return false;
    body.clear();
    put_u64(body, e.player.read([](const game::Player& p) { return p.player_id; }));
    put_u8(body, std::uint8_t(s));
    put_u8(body, std::uint8_t(st.key ? (flags | delta_key) : (flags & ~delta_rolled_back)));
    put_u8(body, 0);
    put_u8(body, 0);
    put_u32(body, e.last_seq);
    body += out_;
    node_.deltas.add();
    node_.delta_bytes.add(out_.size());
    deltas.add();
    delta_bytes.add(out_.size());
    if (st.key) node_.key_deltas.add();
    return true;
}

bool Shard::sync(OwnedPlayer& e, std::uint8_t flags, bool ack) {
    std::string pb, cb;
    const bool p = make_downlink(pb, e, e.player, e.player_base, Stream::player, flags);
    const bool c = make_downlink(cb, e, e.city, e.city_base, Stream::city, flags);
    if (ack && (p || c)) {  // the command's last delta acknowledges it (seq = last_seq)
        std::string& last = c ? cb : pb;
        last[kDownlinkFlags] = char(std::uint8_t(last[kDownlinkFlags]) | delta_ack);
    }
    if (p) node_.to_gateway(e.gateway, l_downlink, std::move(pb));
    if (c) node_.to_gateway(e.gateway, l_downlink, std::move(cb));
    return p || c;
}

void Shard::result(std::uint32_t gateway, std::uint64_t player_id, std::uint32_t seq, Result r) {
    std::string body;
    put_u64(body, player_id);
    put_u32(body, seq);
    put_u8(body, std::uint8_t(r));
    body.append(3, '\0');
    node_.results[std::size_t(r)].add();
    node_.to_gateway(gateway, l_result, std::move(body));
}

bool Shard::refuse(const char*) {
    node_.refused.add();
    return false;
}

std::int32_t Shard::building_level(OwnedPlayer& e, game::Building b) {
    return e.city.read([&](const game::City& c) {
        auto it = c.buildings.find(std::uint32_t(b));
        return it == c.buildings.end() ? 0 : it->second;
    });
}

bool Shard::upgrade(OwnedPlayer& e, std::uint32_t building) {
    std::int32_t max_level = 0;
    std::int64_t per_level = 0;
    config_.read([&](const game::ConfigTable& t) {
        for (const game::BuildingConfig& b : t.buildings)
            if (b.building == building) {
                max_level = b.max_level;
                per_level = b.gold_per_level;
            }
    });
    if (max_level == 0) return refuse("unknown building");
    const std::int32_t level = building_level(e, game::Building(building));
    if (level >= max_level) return refuse("max level");
    const std::int64_t cost = std::int64_t(level + 1) * per_level;
    if (e.player.read([](const game::Player& p) { return p.gold; }) < cost) return refuse("gold");
    e.player.root().gold() -= cost;
    e.city.edit(
        [&](game::City& c) {
            c.buildings[building] = level + 1;
            if (game::Building(building) == game::Building::town_hall) c.level = level + 1;
        },
        64);
    return true;
}

bool Shard::rename(OwnedPlayer& e, std::string_view name) {
    if (name.empty() || name.size() > 16) return refuse("name length");
    for (char ch : name)
        if (ch < 0x20 || ch > 0x7E) return refuse("name characters");
    e.player.edit([&](game::Player& p) { p.name.assign(name); }, 64);
    return true;
}

void Shard::command(std::uint64_t player_id, std::uint32_t gateway, std::uint32_t seq, const std::string& wire) {
    OwnedPlayer* e = find(player_id);
    if (!e) {
        // Sequence rule 5: never forwarded. Moved away: the gateway learns the
        // new node from l_moved. Otherwise it logs the session in again.
        result(gateway, player_id, seq, Result::retry_later);
        if (!moved_.count(player_id)) {
            std::string body;
            put_u64(body, player_id);
            node_.unknowns.add();
            node_.to_gateway(gateway, l_unknown, std::move(body));
        }
        return;
    }
    if (e->gateway != gateway) {  // rule 2: not the gateway the player is bound to
        result(gateway, player_id, seq, Result::retry_later);
        return;
    }
    if (seq <= e->last_seq) {  // rule 1
        result(gateway, player_id, seq, Result::duplicate);
        return;
    }
    e->last_seq = seq;
    node_.commands.add();
    commands.add();
    const auto t0 = Clock::now();
    struct Timer {
        Node& n;
        Clock::time_point t0;
        ~Timer() {
            n.command_ns.add(std::uint64_t(std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now() - t0).count()));
        }
    } timer{node_, t0};
    // The client's bytes: bounds tier, const access, values checked below.
    auto v = client_rx_.view<game::Command>(wire);
    if (!v) {
        refuse("bounds");
        result(gateway, player_id, seq, Result::malformed);
        return;
    }
    const game::Command& c = v->root();
    if (c.player_id != player_id) {
        refuse("player id does not match the session");
        result(gateway, player_id, seq, Result::refused);
        return;
    }
    bool changed = false, ran = true;
    switch (game::CommandKind(c.kind)) {
        case game::CommandKind::collect: {
            const std::int32_t farm = building_level(*e, game::Building::farm);
            auto p = e->player.root();
            p.gold() += 100;
            p.food() += 50 * farm;
            if (node_.options().profile == NewPlayerProfile::slg) collect_item(e->player);
            changed = true;
            break;
        }
        case game::CommandKind::upgrade_building: ran = changed = upgrade(*e, c.target); break;
        case game::CommandKind::rename: ran = changed = rename(*e, c.text.view()); break;
        case game::CommandKind::join_alliance: {
            const auto aid = std::uint64_t(c.arg);
            const std::uint64_t now_in = e->player.read([](const game::Player& p) { return p.alliance_id; });
            if (aid == 0 || aid > kAllianceCount || (now_in != 0 && now_in != aid)) {
                ran = refuse("alliance");
                break;
            }
            if (now_in == aid) break;  // a member already (a join again after a timeout): done, nothing changes
            if (joins_.count(player_id)) {  // one join at a time; this one did not run
                result(gateway, player_id, seq, Result::retry_later);
                return;
            }
            // Answered when the alliance answers: the ack on the delta that
            // sets alliance_id, `accepted` when it is full, `retry_later`
            // after --join-timeout-ms.
            joins_[player_id] = PendingJoin{
                seq, gateway, now_us() + std::uint64_t(node_.options().join_timeout_ms) * 1000};
            const std::uint32_t an = alliance_node(aid, node_.nodes());
            if (an == node_.id()) {
                const std::uint32_t self = node_.id();
                node_.shard_of(aid).post([aid, player_id, self](Shard& s) { s.add_member(aid, player_id, self); });
            } else {
                std::string body;
                put_u64(body, aid);
                put_u64(body, player_id);
                put_u32(body, node_.id());
                put_u32(body, 0);
                node_.to_node(an, n_join, std::move(body));
            }
            return;
        }
        default: ran = refuse("unknown kind"); break;
    }
    if (!ran) {
        result(gateway, player_id, seq, Result::refused);
        return;
    }
    if (changed) e->dirty = true;
    if (!changed || !sync(*e, 0, true)) result(gateway, player_id, seq, Result::accepted);
}

// Idempotent: a member already is admitted again, so a join retried after a
// crash or a timeout converges.
void Shard::add_member(std::uint64_t alliance_id, std::uint64_t player_id, std::uint32_t reply_node) {
    bool admitted = false;
    if (auto it = alliances_.find(alliance_id); it != alliances_.end()) {
        enum JoinState { full, member, room };
        const JoinState state = it->second.read([&](const game::Alliance& a) {
            for (std::uint64_t m : a.members)
                if (m == player_id) return member;
            return a.members.size() >= 1000 ? full : room;
        });
        admitted = state != full;
        if (state == room) {
            admitted = it->second.edit([&](game::Alliance& a) { a.members.push_back(player_id); }, 64);
            dirty_alliances_.insert(alliance_id);
        }
    }
    const std::uint64_t result = admitted ? alliance_id : 0;
    if (reply_node == node_.id()) {
        node_.shard_of(player_id).post([player_id, result](Shard& s) { s.joined(player_id, result); });
    } else {
        std::string body;
        put_u64(body, player_id);
        put_u64(body, result);
        node_.to_node(reply_node, n_joined, std::move(body));
    }
}

void Shard::joined(std::uint64_t player_id, std::uint64_t alliance_id) {
    OwnedPlayer* e = find(player_id);
    if (!e) {
        if (auto m = moved_.find(player_id); m != moved_.end()) {
            std::string body;
            put_u64(body, player_id);
            put_u64(body, alliance_id);
            node_.to_node(m->second, n_joined, std::move(body));
        }
        return;
    }
    bool changed = false;
    if (alliance_id != 0 && e->player.read([](const game::Player& p) { return p.alliance_id; }) == 0) {
        e->player.root().alliance_id() = alliance_id;
        e->dirty = true;
        changed = true;
    }
    answer_join(*e, player_id, changed);
}

// The answer of the join in progress, if any: the ack on the delta when the
// player changed and the join is the last command handled, else `accepted`
// (ran: a full alliance, or a member already). A join that timed out was
// answered then; its late effect travels as a plain delta.
void Shard::answer_join(OwnedPlayer& e, std::uint64_t player_id, bool changed) {
    auto j = joins_.find(player_id);
    if (j == joins_.end()) {
        if (changed) sync(e);
        return;
    }
    const PendingJoin pj = j->second;
    joins_.erase(j);
    const bool ack = changed && pj.seq == e.last_seq && pj.gateway == e.gateway;
    const bool sent = changed && sync(e, 0, ack);
    if (!ack || !sent) result(pj.gateway, player_id, pj.seq, Result::accepted);
}

void Shard::migrate_out(std::uint64_t player_id, std::uint32_t to, std::uint32_t gateway) {
    auto it = players_.find(player_id);
    if (it == players_.end() || to == node_.id() || to >= node_.nodes() || it->second.gateway != gateway) return;
    OwnedPlayer& e = it->second;
    if (auto j = joins_.find(player_id); j != joins_.end()) {  // not known to have run; a join again converges
        result(j->second.gateway, player_id, j->second.seq, Result::retry_later);
        joins_.erase(j);
    }
    std::string player_wire, city_wire;
    if (!e.player.try_save_verified_into(player_wire) || !e.city.try_save_verified_into(city_wire)) {
        node_.save_failures.add();
        return;  // it stays here
    }
    std::string body;
    put_u64(body, player_id);
    put_u32(body, e.gateway);
    put_u32(body, e.last_seq);  // the sequence rules move with the player
    put_u8(body, e.dirty ? 1 : 0);
    body.append(3, '\0');
    put_u32(body, std::uint32_t(player_wire.size()));
    put_u32(body, 0);
    body += player_wire;
    body.append(server_pad(player_wire.size()), '\0');  // the city wire starts 8-byte aligned too
    body += city_wire;
    if (e.detached_us) --detached_;
    players_.erase(it);
    players = players_.size();
    node_.give_place();
    moved_[player_id] = to;
    node_.migrations_out.add();
    node_.to_node(to, n_migrate, std::move(body));
}

void Shard::migrate_in(std::uint64_t player_id, std::uint32_t gateway, std::uint32_t last_seq, bool dirty,
                       const std::string& player_wire, const std::string& city_wire) {
    auto made = make_owned();
    if (!made || !peer_rx_.reload(made->player, player_wire) || !peer_rx_.reload(made->city, city_wire)) {
        std::fprintf(stderr, "node %u: migration of %llu refused\n", node_.id(), ull(player_id));
        return;
    }
    OwnedPlayer& e = *made;
    node_.players_total.fetch_add(1);  // a migration is admitted over --max-players
    moved_.erase(player_id);
    e.gateway = gateway;
    e.last_seq = last_seq;
    e.dirty = dirty;
    OwnedPlayer& slot = players_.insert_or_assign(player_id, std::move(e)).first->second;
    players = players_.size();
    // The directory first, then the gateway: later logins and frames come here.
    if (!redis_.set(route_key(player_id), std::to_string(node_.id())))
        std::fprintf(stderr, "node %u: directory write failed: %s\n", node_.id(), redis_.error().c_str());
    std::string body;
    put_u64(body, player_id);
    put_u32(body, node_.id());
    put_u32(body, 0);
    node_.to_gateway(gateway, l_moved, std::move(body));
    node_.migrations_in.add();
    sync(slot);  // new baselines: the client gets key deltas (with last_seq) from its new owner
}

// ---- Node implementation ----------------------------------------------------------

void Node::on_frame(Conn& c, std::uint8_t type, std::string_view body) {
    Link& link = *static_cast<Link*>(c.user);
    Reader r{body};
    // Handshakes: the first frame of every incoming link.
    if (type == l_hello || type == n_hello) {
        const std::uint32_t peer_id = r.u32();
        (void)r.u32();
        const std::string hello(r.rest());
        std::string ack, reply;
        bool accepted;
        if (type == l_hello) {
            accepted = accept_schema_hello<game::Player, game::City, game::Command>(hello, ack, "logic").accepted();
        } else {
            accepted = accept_schema_hello<game::Player, game::City, game::Alliance>(hello, ack, "logic").accepted();
        }
        put_u32(reply, id());
        if (type == l_hello) {  // the gateway learns the shard count and sees a restart in the incarnation
            put_u32(reply, std::uint32_t(shards_.size()));
            put_u64(reply, incarnation_);
        } else {
            put_u32(reply, 0);
        }
        reply += ack;
        loop_.send(c, type == l_hello ? l_ack : n_ack, reply);
        if (!r.ok || !accepted) {
            std::fprintf(stderr, "node %u: link refused\n", id());
            loop_.close_after_send(c);
            return;
        }
        link.kind = type == l_hello ? Link::gateway : Link::node;
        link.id = peer_id;
        if (type == l_hello) {
            gateways_[peer_id] = c.id;
            std::fprintf(stderr, "node %u: gateway %u connected\n", id(), peer_id);
        }
        return;
    }
    if (type == n_ack) {  // on our outgoing link to another node
        const std::uint32_t peer = r.u32();
        (void)r.u32();
        const bool ok = r.ok && peer < nodes() &&
                        bool(read_schema_ack<game::Player, game::City, game::Alliance>(std::string(r.rest())));
        if (!ok) {
            loop_.close(c);
            return;
        }
        peer_verified_[peer] = true;
        peer_backoff_[peer].reset();
        std::fprintf(stderr, "node %u: link to node %u verified\n", id(), peer);
        return;
    }
    if (link.kind == Link::unknown) {  // nothing before the handshake
        loop_.close(c);
        return;
    }
    switch (type) {
        case l_login: {
            const auto pid = r.u64();
            const std::uint8_t flags = r.u8();
            r.uint(3);
            const std::uint32_t floor = r.u32();
            const std::uint32_t gw = link.id;
            if (r.ok) shard_of(pid).post([pid, gw, flags, floor](Shard& s) { s.login(pid, gw, flags, floor); });
            break;
        }
        case l_command: {
            const auto pid = r.u64();
            const auto seq = r.u32();
            (void)r.u32();
            const std::uint32_t gw = link.id;
            if (!r.ok) break;
            Shard& shard = shard_of(pid);
            if (shard.backlog() > opt_.max_queue) {  // overloaded: turned away here, the shard never sees it
                std::string body;
                put_u64(body, pid);
                put_u32(body, seq);
                put_u8(body, std::uint8_t(Result::busy));
                body.append(3, '\0');
                busy.add();
                results[std::size_t(Result::busy)].add();
                loop_.send(c, l_result, body);
                break;
            }
            shard.post([pid, gw, seq, w = std::string(r.rest())](Shard& s) { s.command(pid, gw, seq, w); });
            break;
        }
        case l_logout: {
            const auto pid = r.u64();
            const std::uint32_t gw = link.id;
            if (r.ok) shard_of(pid).post([pid, gw](Shard& s) { s.logout(pid, gw); });
            break;
        }
        case l_resync: {
            const auto pid = r.u64();
            const std::uint32_t gw = link.id;
            if (r.ok) shard_of(pid).post([pid, gw](Shard& s) { s.resync(pid, gw); });
            break;
        }
        case l_migrate: {
            const auto pid = r.u64();
            const auto to = r.u32();
            const std::uint32_t gw = link.id;
            if (r.ok) shard_of(pid).post([pid, to, gw](Shard& s) { s.migrate_out(pid, to, gw); });
            break;
        }
        case n_join: {
            const auto aid = r.u64();
            const auto pid = r.u64();
            const auto reply = r.u32();
            if (r.ok && reply < nodes())
                shard_of(aid).post([aid, pid, reply](Shard& s) { s.add_member(aid, pid, reply); });
            break;
        }
        case n_joined: {
            const auto pid = r.u64();
            const auto aid = r.u64();
            if (r.ok) shard_of(pid).post([pid, aid](Shard& s) { s.joined(pid, aid); });
            break;
        }
        case n_migrate: {
            const auto pid = r.u64();
            const auto gw = r.u32();
            const auto last_seq = r.u32();
            const bool dirty = r.u8() != 0;
            r.uint(3);
            const std::size_t psize = r.u32();
            (void)r.u32();
            std::string_view rest = r.rest();
            const std::size_t city_at = psize + server_pad(psize);
            if (!r.ok || city_at > rest.size()) break;
            shard_of(pid).post([pid, gw, last_seq, dirty, pw = std::string(rest.substr(0, psize)),
                                cw = std::string(rest.substr(city_at))](Shard& s) {
                s.migrate_in(pid, gw, last_seq, dirty, pw, cw);
            });
            break;
        }
        default: loop_.close(c); break;
    }
}

void Node::connect_peers() {
    const std::uint64_t now = now_us();
    for (std::uint32_t j = 0; j < nodes(); ++j) {
        if (j == id()) continue;
        if (Conn* c = peer_out_[j] ? loop_.find(peer_out_[j]) : nullptr) {
            if (peer_verified_[j] || now - peer_started_us_[j] <= 3'000'000) continue;
            loop_.close(*c);  // the handshake did not finish
        }
        if (peer_out_[j] && peer_verified_[j]) peer_backoff_[j].reset();  // a verified link dropped: at once
        peer_out_[j] = 0;
        peer_verified_[j] = false;
        if (!peer_backoff_[j].due(now)) continue;
        peer_backoff_[j].attempt(now);
        std::string host;
        std::uint16_t port = 0;
        if (!parse_host_port(opt_.nodes[j], host, port)) continue;
        const int fd = connect_tcp_async(host, port);
        if (fd < 0) continue;
        Conn& c = loop_.connect(fd, Framing::server, kServerFrameLimit);
        peer_started_us_[j] = now;
        links_.push_back(std::make_unique<Link>());
        links_.back()->kind = Link::node;
        links_.back()->id = j;
        c.user = links_.back().get();
        peer_out_[j] = c.id;
        std::string hello;
        put_u32(hello, id());
        put_u32(hello, 0);
        hello += make_schema_hello<game::Player, game::City, game::Alliance>("node-" + std::to_string(id()),
                                                                              XSchemaRole::server);
        loop_.send(c, n_hello, hello);
    }
}

void Node::publish() {
    gateways_up_.set(std::int64_t(gateways_.size()));
    for (std::uint32_t j = 0; j < nodes(); ++j)
        peer_up_[j]->set(j != id() && peer_out_[j] && peer_verified_[j] && loop_.find(peer_out_[j]) ? 1 : 0);
}

std::string Node::metrics() {
    PromText m;
    const std::string node_label = PromText::label("node", std::to_string(id()));
    for (std::size_t i = 0; i < shards_.size(); ++i) {
        const Shard& s = *shards_[i];
        const std::string l = node_label + "," + PromText::label("shard", std::to_string(i));
        m.gauge("gs_node_players", "Players loaded on the shard.", double(s.players.load()), l);
        m.counter("gs_node_commands_total", "Client commands the shard handled.", double(s.commands.get()), l);
        m.counter("gs_node_deltas_total", "Deltas the shard wrote for clients.", double(s.deltas.get()), l);
        m.counter("gs_node_delta_bytes_total", "Bytes of the deltas the shard wrote.", double(s.delta_bytes.get()), l);
        m.gauge("gs_node_shard_queue_depth", "Jobs waiting in the shard's mailbox.", double(s.queue_depth.get()), l);
        m.gauge("gs_node_shard_max_stall_seconds", "The longest job or save round on the shard thread since start.",
                double(s.max_job_us.get()) / 1e6, l);
    }
    m.gauge("gs_node_players_total", "Players loaded on the node (all shards).", double(players_total.load()), node_label);
    m.counter("gs_node_logins_total", "Logins (players loaded or created).", double(logins.get()), node_label);
    m.counter("gs_node_logouts_total", "Players unloaded at their gateway's l_logout.", double(logouts.get()), node_label);
    m.counter("gs_node_kicks_total", "Sessions taken over through another gateway (l_kick sent).", double(kicks.get()),
              node_label);
    m.counter("gs_node_full_total", "Logins refused: --max-players reached (or no memory for the buffers).",
              double(full.get()), node_label);
    m.counter("gs_node_busy_total", "Commands answered busy on the IO thread: the shard's mailbox was over --max-queue.",
              double(busy.get()), node_label);
    m.counter("gs_node_detached_unloads_total", "Players unloaded after their gateway link stayed down for the grace period.",
              double(detached_unloads.get()), node_label);
    m.counter("gs_node_join_timeouts_total", "Alliance joins answered retry_later after --join-timeout-ms.",
              double(join_timeouts.get()), node_label);
    m.counter("gs_node_job_failures_total", "Shard jobs that threw and were dropped.", double(job_failures.get()),
              node_label);
    m.counter("gs_node_save_failures_total", "Entities that could not be written out (kept dirty).",
              double(save_failures.get()), node_label);
    m.counter("gs_node_creates_total", "New players created.", double(creates.get()), node_label);
    m.counter("gs_node_refused_total", "Commands refused (bounds check, session, game rules).", double(refused.get()),
              node_label);
    m.counter("gs_node_key_deltas_total", "Key deltas written.", double(key_deltas.get()), node_label);
    m.counter("gs_node_dropped_downlinks_total", "Downlinks for a gateway with no link.", double(dropped_downlinks.get()),
              node_label);
    m.counter("gs_node_migrations_out_total", "Players migrated to another node.", double(migrations_out.get()), node_label);
    m.counter("gs_node_migrations_in_total", "Players migrated from another node.", double(migrations_in.get()), node_label);
    for (std::size_t i = 0; i < kResultCodes; ++i)
        m.counter("gs_node_results_total", "Command results sent as l_result (acks travel on deltas), by code.",
                  double(results[i].get()), node_label + "," + PromText::label("code", result_name(Result(i))));
    m.counter("gs_node_unknown_total", "Commands for a player this node does not hold (l_unknown sent).",
              double(unknowns.get()), node_label);
    m.counter("gs_node_redirects_total", "Logins sent to the node a player moved to.", double(redirects.get()),
              node_label);
    m.counter("gs_node_load_failures_total", "Logins refused: the player could not be loaded.",
              double(load_failures.get()), node_label);
    m.counter("gs_node_rollbacks_total", "Resumed sessions whose player had to be loaded again (rolled_back).",
              double(rollbacks.get()), node_label);
    m.counter("gs_node_command_seconds_total", "Shard time spent in commands.", double(command_ns.get()) / 1e9, node_label);
    m.gauge("gs_node_gateways", "Gateways with a link to this node.", double(gateways_up_.get()), node_label);
    for (std::uint32_t j = 0; j < nodes(); ++j) {
        if (j == id()) continue;
        m.gauge("gs_node_peer_up", "1 while the link to the other node is verified.", double(peer_up_[j]->get()),
                node_label + "," + PromText::label("peer", std::to_string(j)));
    }
    m.counter("gs_storage_writes_total", "Saves Redis confirmed.", double(persister_.writes.get()), node_label);
    m.counter("gs_storage_write_bytes_total", "Bytes of the saves Redis confirmed.", double(persister_.bytes.get()),
              node_label);
    m.counter("gs_storage_batches_total", "Pipelined save rounds.", double(persister_.batches.get()), node_label);
    m.counter("gs_storage_failures_total", "Save rounds that failed.", double(persister_.failures.get()), node_label);
    m.gauge("gs_storage_backlog_entities", "Saves not yet confirmed by Redis.", double(persister_.backlog_entities.get()),
            node_label);
    m.gauge("gs_storage_backlog_bytes", "Bytes of the saves not yet confirmed.", double(persister_.backlog_bytes.get()),
            node_label);
    m.gauge("gs_loop_max_stall_seconds", "The longest IO loop iteration since start.", double(loop_.max_stall_us()) / 1e6,
            node_label);
    m.gauge("gs_loop_pending_out_bytes", "Bytes queued on the links and not yet written.", double(loop_.pending_out()),
            node_label);
    m.gauge("gs_loop_connections", "Open connections of the IO loop.", double(loop_.open_connections()), node_label);
    process_metrics(m);
    return m.str();
}

void Node::report() {
    const std::uint64_t now = now_us();
    if (now - last_report_us_ < 5'000'000) return;
    const double secs = double(now - last_report_us_) / 1e6;
    std::uint64_t players = 0;
    for (auto& s : shards_) players += s->players.load();
    const std::uint64_t cmds = commands.get(), ds = deltas.get();
    std::fprintf(stderr,
                 "node %u: players %llu | commands %.0f/s (%.2f us in shard) refused %llu | deltas %.0f/s, %.1f B avg, %llu key | "
                 "saves %llu (%.1f MB, %llu batches) | migrations out %llu in %llu | unknown %llu\n",
                 id(), ull(players), double(cmds - last_commands_) / secs,
                 cmds ? double(command_ns.get()) / double(cmds) / 1000.0 : 0.0, ull(refused.get()),
                 double(ds - last_deltas_) / secs, ds ? double(delta_bytes.get()) / double(ds) : 0.0,
                 ull(key_deltas.get()), ull(persister_.writes.get()), double(persister_.bytes.get()) / 1e6,
                 ull(persister_.batches.get()), ull(migrations_out.get()), ull(migrations_in.get()),
                 ull(unknowns.get()));
    last_report_us_ = now;
    last_commands_ = cmds;
    last_deltas_ = ds;
}

int Node::run() {
    if (opt_.node >= opt_.nodes.size()) {
        std::fprintf(stderr, "gs_logic: --node must index --nodes\n");
        return 2;
    }
    std::string host;
    std::uint16_t port = 0;
    if (!parse_host_port(opt_.nodes[opt_.node], host, port)) return 2;
    const int lfd = listen_tcp(port);
    if (lfd < 0) {
        std::fprintf(stderr, "gs_logic: cannot listen on %u\n", port);
        return 1;
    }
    if (!persister_.start()) {
        std::fprintf(stderr, "gs_logic: cannot connect to redis %s\n", opt_.redis.c_str());
        return 1;
    }
    config_wire_ = build_config();
    for (std::uint32_t i = 0; i < opt_.shards; ++i) shards_.push_back(std::make_unique<Shard>(*this));
    for (auto& s : shards_)
        if (!s->start()) {
            std::fprintf(stderr, "gs_logic: shard start failed (redis or config)\n");
            return 1;
        }
    peer_out_.assign(nodes(), 0);
    peer_verified_.assign(nodes(), false);
    peer_backoff_.assign(nodes(), Backoff{});
    peer_started_us_.assign(nodes(), 0);
    for (std::uint32_t j = 0; j < nodes(); ++j) peer_up_.push_back(std::make_unique<Gauge>());
    if (opt_.admin_port) {
        admin_.route("GET", "/metrics", [this](const AdminRequest&) {
            return AdminResponse{200, metrics(), "text/plain; version=0.0.4; charset=utf-8"};
        });
        admin_.route("GET", "/healthz", [](const AdminRequest&) { return AdminResponse{200, "ok\n"}; });
        if (!admin_.start(opt_.admin_port)) {
            std::fprintf(stderr, "gs_logic: cannot listen on admin port %u\n", opt_.admin_port);
            return 1;
        }
    }

    loop_.listen(lfd, Framing::server, kServerFrameLimit, [this](Conn& c) {
        links_.push_back(std::make_unique<Link>());
        c.user = links_.back().get();
    });
    loop_.on_frame([this](Conn& c, std::uint8_t t, std::string_view b) { on_frame(c, t, b); });
    loop_.on_close([this](Conn& c) {
        Link& l = *static_cast<Link*>(c.user);
        if (l.kind == Link::gateway && gateways_.count(l.id) && gateways_[l.id] == c.id) {
            gateways_.erase(l.id);
            std::fprintf(stderr, "node %u: gateway %u lost, its players detached\n", id(), l.id);
            const std::uint32_t gw = l.id;
            for (auto& s : shards_) s->post([gw](Shard& sh) { sh.gateway_lost(gw); });
        }
    });
    std::fprintf(stderr, "node %u: listening on %u, %u shards, redis %s, protocol %u\n", id(), port, opt_.shards,
                 opt_.redis.c_str(), kProtocolVersion);
    last_report_us_ = now_us();
    loop_.run(200, [this] {
        if (g_stop) loop_.stop();
        connect_peers();
        publish();
        report();
    });
    admin_.stop();
    for (auto& s : shards_) s->stop();
    persister_.stop();
    std::fprintf(stderr, "node %u: stopped; %llu saves written\n", id(), ull(persister_.writes.get()));
    return 0;
}

std::vector<std::string> split(const std::string& s) {
    std::vector<std::string> out;
    std::size_t start = 0;
    while (start <= s.size()) {
        const auto comma = s.find(',', start);
        out.push_back(s.substr(start, comma == std::string::npos ? std::string::npos : comma - start));
        if (comma == std::string::npos) break;
        start = comma + 1;
    }
    return out;
}

}  // namespace
}  // namespace gs

namespace {
const char* const kUsage =
    "usage: gs_logic --node I --nodes h:p,h:p [--shards N] [--redis h:p] [--flush-ms MS] [--admin-port P]\n"
    "                [--new-player-profile minimal|slg] [--detach-grace-ms MS] [--max-players N]\n"
    "                [--max-queue JOBS] [--join-timeout-ms MS]\n";
}  // namespace

int main(int argc, char** argv) {
    gs::Options o;
    for (int i = 1; i + 1 < argc; i += 2) {
        const std::string k = argv[i], v = argv[i + 1];
        if (k == "--node") o.node = std::uint32_t(std::strtoul(v.c_str(), nullptr, 10));
        else if (k == "--nodes") o.nodes = gs::split(v);
        else if (k == "--shards") o.shards = std::uint32_t(std::strtoul(v.c_str(), nullptr, 10));
        else if (k == "--redis") o.redis = v;
        else if (k == "--flush-ms") o.flush_ms = std::atoi(v.c_str());
        else if (k == "--admin-port") o.admin_port = std::uint16_t(std::strtoul(v.c_str(), nullptr, 10));
        else if (k == "--detach-grace-ms") o.detach_grace_ms = std::atoi(v.c_str());
        else if (k == "--max-players") o.max_players = std::strtoull(v.c_str(), nullptr, 10);
        else if (k == "--max-queue") o.max_queue = std::strtoull(v.c_str(), nullptr, 10);
        else if (k == "--join-timeout-ms") o.join_timeout_ms = std::atoi(v.c_str());
        else if (k == "--new-player-profile" && gs::parse_profile(v, o.profile)) {
        } else {
            std::fprintf(stderr, "%s", kUsage);
            return 2;
        }
    }
    if (o.nodes.empty() || o.shards == 0) {
        std::fprintf(stderr, "%s", kUsage);
        return 2;
    }
    std::signal(SIGINT, gs::on_signal);
    std::signal(SIGTERM, gs::on_signal);
    gs::Node node(o);
    return node.run();
}
