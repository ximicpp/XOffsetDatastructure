// gs_logic: a logic node of the game server demo (demo/gameserver/README.md).
//
// Threads:
//   - N shard threads, each with its own event loop (net.hpp). A shard owns
//     its entities (players with their cities, alliances): one XBuffer
//     per entity, used by that thread only. Each gateway has one link to
//     each shard, and a player's frames travel on the link to its shard
//     (shard_index in game.hpp). A command is read in place in the link's
//     receive buffer (XReceiver::view, no copy), its rules change the
//     player in place and touch what they change, and its deltas are
//     written straight into the link's send buffer (save_delta_into into a
//     span, touched_only); the loop writes each link once per wakeup. On
//     the command path no frame changes threads and nothing is allocated
//     or copied in between;
//   - the IO thread runs the listening socket and the links to and from the
//     other logic nodes. It answers nothing to a gateway itself: it checks a
//     gateway link's hello and hands the link to the shard the hello names;
//   - storage (store.hpp): one write-behind thread that saves dirty entities
//     to Redis, two loader threads that claim and load them. A shard thread
//     never waits for Redis: a load is a request whose answer comes back as
//     a job posted to the shard's loop.
//
// Every frame and job between threads and processes carries ids and bytes,
// never a reference into another thread's buffers. Messages between shards
// and nodes (alliance joins, migrations) are jobs posted to the loops.
//
// Deltas: --baseline copy (the default) keeps a copy of what each client
// holds and compares the blocks the rules touched; --baseline touches keeps
// no copy and sends the touched bytes (XDeltaRecord::touches), which saves
// a copy of every player and city. Debug and sanitizer builds also send a
// digest with each delta (--delta-digest on), so a change the rules did not
// touch fails at the client (digest_mismatch) instead of going unnoticed.
//
// Commands follow the sequence rules of protocol.hpp: the shard keeps
// last_seq per loaded player, runs only commands from the gateway the player
// is bound to with seq > last_seq, and answers every command, with the ack
// flag on its last delta or with an l_result.
//
// Ownership: Redis holds one owner record per entity, and every save checks
// it in the same script (store.hpp). A login claims the player (a claim
// another live node holds answers redirect); a save the owner check refuses
// makes the shard give the entity up; a node whose incarnation is no longer
// current in Redis stops serving and exits with status 3.
//
// Failures: when a gateway's link drops, its players are detached and, if no
// gateway binds them again within --detach-grace-ms, saved and unloaded. A
// login through another gateway takes the player over and the old gateway
// gets l_kick. --max-players caps the players loaded (l_login_fail(full)). A
// shard that falls behind reads its links more slowly; the gateway turns
// commands away with busy once a link holds 4 MiB it could not send. While
// Redis does not take the saves, the backlog keeps the newest
// save of each entity; when the oldest change waits more than 5 x
// --flush-ms, new logins get storage_unavailable and /healthz answers 503.
// At shutdown every entity is saved and released; what Redis has not
// confirmed within --shutdown-timeout-ms goes to --spill-file (exit status
// 4) and is written at the next start. Shard threads use the library's try_*
// entry points, and a frame or job that throws anyway is logged, counted and
// dropped: the node keeps running. Links to the other nodes connect without
// blocking and back off.
//
// Migrations are a two-step handoff (migrate.hpp): the source keeps the
// player until the target confirms it took the owner record over, and asks
// Redis when no answer comes. On the admin port (127.0.0.1): POST /migrate
// (players to another node), /drain (every player to the other nodes, new
// logins redirected: before a stop), /rebalance (players whose home is
// another live node go there: after a restart) and /reload-config (the
// --config-file table again, one shard at a time). A rolling upgrade is
// drain, SIGTERM, start the new release, rebalance, node by node.
//
// Built twice from this file: gs_logic (the current release) and
// gs_logic_v1 (GS_LOGIC_V1: the previous release, game_v1::Player, which
// has no vip_level and leaves those bytes alone). Both are one schema family,
// so they share links, saves and migrations during a rolling upgrade.
#include "gs/admin.hpp"
#include "gs/auth.hpp"
#include "gs/game.hpp"
#include "gs/metrics.hpp"
#include "gs/migrate.hpp"
#include "gs/net.hpp"
#include "gs/store.hpp"
#include "xbuffer_handshake.hpp"
#include "xbuffer_receiver.hpp"

#include <atomic>
#include <cerrno>
#include <condition_variable>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <future>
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

#ifdef GS_LOGIC_V1
using PlayerRecord = game_v1::Player;
constexpr const char* kRelease = "1 (game_v1::Player)";
#else
using PlayerRecord = game::Player;
constexpr const char* kRelease = "2";
// Release 2's rule: collect raises vip_level by one, up to this.
constexpr std::int32_t kMaxVipLevel = 1000;
#endif

constexpr std::uint32_t kAnyGateway = ~std::uint32_t{0};  // migrate_out from the node's own admin port
constexpr std::size_t kMaxOutgoing = 64;                   // migrations in progress per shard (drain, rebalance)

std::atomic<bool> g_stop{false};
void on_signal(int) { g_stop = true; }

// Debug and sanitizer builds send a digest with each delta by default: a
// change the rules did not touch fails at the client.
#if defined(__has_feature)
#if __has_feature(address_sanitizer) || __has_feature(thread_sanitizer)
#define GS_SANITIZER_BUILD 1
#endif
#endif
#if defined(__SANITIZE_ADDRESS__) || defined(__SANITIZE_THREAD__)
#define GS_SANITIZER_BUILD 1
#endif
#if !defined(NDEBUG) || defined(GS_SANITIZER_BUILD)
constexpr bool kDeltaDigestDefault = true;
#else
constexpr bool kDeltaDigestDefault = false;
#endif

struct Options {
    std::uint32_t node = 0;
    std::vector<std::string> nodes;  // host:port of every logic node, this one included
    std::uint32_t shards = 4;
    std::string bind_address = "127.0.0.1";  // the node port's address (--bind; 0.0.0.0: every interface)
    std::string redis = "127.0.0.1:6379";
    int flush_ms = 1000;  // how often dirty entities are saved
    std::uint16_t admin_port = 0;  // 0: no admin port
    NewPlayerProfile profile = NewPlayerProfile::minimal;
    int detach_grace_ms = 30000;      // a player whose gateway link dropped: unloaded after this
    std::uint64_t max_players = 0;    // players loaded on the node (0: no limit)
    int join_timeout_ms = 2000;       // an alliance join not answered in time: retry_later
    int shutdown_timeout_ms = 10000;  // shutdown waits this long for Redis to confirm the saves
    std::string spill_file;           // the saves Redis did not confirm at shutdown (default gs_logic.<node>.spill)
    std::string config_file;          // the configuration table (a ConfigTable save); empty: the built-in one
    XDeltaRecord baseline = XDeltaRecord::copy;  // what a client's baseline keeps (--baseline copy|touches)
    bool delta_digest = kDeltaDigestDefault;     // each delta carries the digest of its result
};

unsigned long long ull(std::uint64_t v) { return static_cast<unsigned long long>(v); }

bool read_file(const std::string& path, std::string& out, std::string& error);

class Node;

// ---- Shard: one thread and its event loop, the only user of its entities -------------

class Shard {
public:
    Shard(Node& node, std::uint32_t index) : node_(node), index_(index) {}

    bool start(const std::string& config);
    void stop() {
        loop_.post([this] { loop_.stop(); });
        if (worker_.joinable()) worker_.join();
    }
    // Any thread: run the job on the shard's thread.
    void post(std::function<void(Shard&)> job) {
        queue_depth.add(1);
        loop_.post([this, j = std::move(job)] {
            queue_depth.add(-1);
            run_job("job", [&] { j(*this); });
        });
    }
    // From the IO thread: a gateway link whose hello named this shard. The
    // shard sends the handshake's answer (`ack`) and serves the link.
    void link_gateway(int fd, std::uint32_t gateway, std::string ack, std::string unread);

    // ---- Frames from the gateways (on this shard's thread) ----
    void login(std::uint64_t player_id, std::uint32_t gateway, std::uint8_t request_flags, std::uint32_t seq_floor);
    void logout(std::uint64_t player_id, std::uint32_t gateway);
    void resync(std::uint64_t player_id, std::uint32_t gateway);
    // `wire`: the command's bytes in the link's receive buffer.
    void command(std::uint64_t player_id, std::uint32_t gateway, std::uint32_t seq, std::string_view wire);

    // ---- Jobs ----
    void add_member(std::uint64_t alliance_id, std::uint64_t player_id, std::uint32_t reply_node);
    void joined(std::uint64_t player_id, std::uint64_t alliance_id);
    // Migrations (migrate.hpp). migrate_out: one player (gateway: the
    // player's, or kAnyGateway); migrate_some: up to `count` players, the
    // number started.
    void migrate_out(std::uint64_t player_id, std::uint32_t to, std::uint32_t gateway);
    std::size_t migrate_some(std::uint32_t to, std::size_t count);
    void migrate_in(const MigrateFrame& f);
    void migrate_acked(const MigrateAck& a);
    // Drain and rebalance: starts the migrations they call for, up to
    // kMaxOutgoing at a time (also every 100 ms while one is on).
    void pump_moves();
    // A new configuration table (a ConfigTable save, checked by the node).
    bool reload_config(const std::string& wire);
    void gateway_lost(std::uint32_t gateway);
    // Storage answers (store.hpp), posted by the loader and writer threads.
    void claimed(std::uint64_t player_id, const std::string& token, LoadResult r);
    void alliance_claimed(std::uint64_t alliance_id, const std::string& token, LoadResult r);
    void transferred(std::uint64_t player_id, const std::string& token, LoadResult r);
    void resolved(std::uint64_t player_id, std::uint64_t migration, const LoadResult& r);
    void fenced(EntityKind kind, std::uint64_t id, const std::string& token);

    std::atomic<std::uint64_t> players{0};
    std::atomic<std::uint64_t> outgoing{0};  // players being handed to another node
    Gauge config_version;
    Gauge config_reload_ns;  // how long the shard's loop took to take the last table
    // Read by the admin thread; added to by this shard's thread only.
    LocalCounter commands, deltas, delta_bytes, key_deltas, refused, command_ns;
    LocalCounter results[kResultCodes];  // l_result frames, by code (acks travel on deltas)
    Gauge queue_depth;                   // jobs posted to the loop, not run yet
    Gauge gateways_linked;               // gateways with a link to this shard
    std::uint64_t max_stall_us() const { return loop_.max_stall_us(); }
    std::uint64_t pending_out() const { return loop_.pending_out(); }

private:
    struct OwnedPlayer {
        OwnedPlayer(XBuffer<PlayerRecord> p, XBuffer<game::City> c, XDeltaRecord record)
            : player(std::move(p)), city(std::move(c)), player_base(record), city_base(record) {}
        XBuffer<PlayerRecord> player;
        XBuffer<game::City> city;
        XDeltaBaseline player_base;  // what the client holds
        XDeltaBaseline city_base;
        std::uint32_t gateway = 0;   // the gateway the player is bound to: the only one whose commands run
        std::uint32_t last_seq = 0;  // the highest command seq handled
        bool dirty = false;
        std::uint64_t detached_us = 0;  // nonzero: its gateway's link dropped then
        std::string token;              // its owner token in Redis
        bool migrating = false;         // being handed to another node (outgoing_): commands get retry_later
        std::uint64_t next_move_us = 0;  // a drain does not try to move it again before then
    };
    // A login waiting for its claim (the loader's answer).
    struct LoginRequest {
        std::uint32_t gateway = 0;
        std::uint8_t flags = 0;
        std::uint32_t seq_floor = 0;
    };
    struct Loading {
        std::string token;  // empty: waiting for the writer to confirm this node's saves of the player
        LoginRequest login;
        std::uint64_t since_us = 0;
        bool cancelled = false;  // logged out meanwhile: the claim is released when it comes back
    };
    // A migrated player waiting for its owner record to move here
    // (transfer). The gateway does not know yet: it hears l_moved when the
    // player is taken over.
    struct Arriving {
        explicit Arriving(OwnedPlayer p) : e(std::move(p)) {}
        OwnedPlayer e;
        std::string from_token;
        std::uint32_t from_node = 0;
        std::uint64_t migration = 0;  // the source's id, for the ack
        bool in_flight = false;
        std::uint64_t retry_us = 0;
        std::optional<LoginRequest> login;  // a login that came meanwhile: answered on arrival
        bool unload_after = false;          // logged out meanwhile
    };
    // A player this shard is handing to another node: it stays in players_
    // (migrating), its commands get retry_later, until the target answers
    // or Redis decides (migrate.hpp).
    struct Outgoing {
        std::uint64_t id = 0;  // the migration id of n_migrate and its ack
        std::uint32_t to = 0;
        std::uint64_t deadline_us = 0;  // no ack by then: Redis decides
        bool asked = false;      // Redis decides (an ack that comes now is not used)
        bool in_flight = false;  // the re-key is with the loader
        std::uint64_t retry_us = 0;
        std::string new_token;               // the re-key's token
        std::optional<LoginRequest> login;   // a login meanwhile: answered when the migration ends
        bool logout = false;                 // logged out meanwhile
        bool resync = false;                 // key deltas asked for meanwhile
    };
    // An alliance join waiting for the alliance's answer (or its timeout).
    struct PendingJoin {
        std::uint32_t seq = 0;
        std::uint32_t gateway = 0;
        std::uint64_t deadline_us = 0;
    };

    std::optional<OwnedPlayer> make_owned();

    void run();
    template <typename F>
    void run_job(const char* what, F&& f);
    void tick();          // housekeeping and saves
    void housekeeping();  // detached players past the grace period, joins past their timeout
    void on_frame(Conn& c, std::uint8_t type, std::string_view body);
    void on_close(Conn& c);
    Conn* gateway_link(std::uint32_t gateway) {
        auto it = gateways_.find(gateway);
        return it == gateways_.end() ? nullptr : loop_.find(it->second);
    }
    void to_gateway(std::uint32_t gateway, std::uint8_t type, std::string_view body);
    void unload(std::unordered_map<std::uint64_t, OwnedPlayer>::iterator it);
    void answer_join(OwnedPlayer& e, std::uint64_t player_id, bool changed);
    void boot_alliances();
    void answer_login(OwnedPlayer& e, std::uint64_t player_id, std::uint8_t flags);
    void release_only(EntityKind kind, std::uint64_t id, const std::string& token);
    void claim(std::uint64_t player_id, Loading& w);
    void start_transfer(std::uint64_t player_id, Arriving& a);
    bool start_migration(std::uint64_t player_id, OwnedPlayer& e, std::uint32_t to);
    void resolve(std::uint64_t player_id, Outgoing& m);
    // The migration ended: moved (the target holds the player), kept (it is
    // served here again; with the re-key's token when Redis decided) or
    // lost (given up).
    void finish_out(std::uint64_t player_id, MigrationOutcome how, const std::string* new_token = nullptr);
    void ack_migration(std::uint32_t node, std::uint64_t player_id, std::uint64_t migration, bool ok);
    void drop(std::unordered_map<std::uint64_t, OwnedPlayer>::iterator it);  // without a save
    OwnedPlayer* find(std::uint64_t id) {
        auto it = players_.find(id);
        return it == players_.end() ? nullptr : &it->second;
    }
    void create(OwnedPlayer& e, std::uint64_t player_id);
    bool save(OwnedPlayer& e, bool release = false);
    bool save_alliance(std::uint64_t alliance_id, bool release);
    // A save round: the players dirty at its start, saved a slice at a time
    // so that jobs run between the slices (a round at 10,000 dirty players
    // takes tens of milliseconds).
    void start_save_round();
    void save_slice();
    bool saving() const { return save_pos_ < save_ids_.size(); }
    // Writes the deltas of the streams named (kPlayer, kCity) into the
    // player's gateway link; with `ack`, the last one carries the ack flag.
    // False when none was written (nothing changed, or no link).
    enum Streams : unsigned { kPlayer = 1, kCity = 2, kBoth = 3 };
    bool sync(OwnedPlayer& e, std::uint64_t player_id, unsigned streams, std::uint8_t flags = 0, bool ack = false);
    // One l_downlink frame written in place; the offset of its flags byte in
    // c.out, or npos when nothing was written.
    template <typename T>
    std::size_t write_downlink(Conn& c, std::uint64_t player_id, std::uint32_t last_seq, XBuffer<T>& buffer,
                               XDeltaBaseline& base, Stream s, std::uint8_t flags);
    void result(std::uint32_t gateway, std::uint64_t player_id, std::uint32_t seq, Result r);
    void login_fail(std::uint32_t gateway, std::uint64_t player_id, LoginFail why, std::uint32_t node = 0);
    bool refuse(const char* why);
    bool upgrade(OwnedPlayer& e, std::uint32_t building);
    bool rename(OwnedPlayer& e, std::string_view name);
    std::int32_t building_level(OwnedPlayer& e, game::Building b);

    Node& node_;
    const std::uint32_t index_;
    std::thread worker_;
    Loop loop_;

    // Used by this shard's thread only.
    struct GatewayLink {
        std::uint32_t gateway = 0;
    };
    std::unordered_map<std::uint64_t, std::unique_ptr<GatewayLink>> links_;  // conn id -> its gateway
    std::unordered_map<std::uint32_t, std::uint64_t> gateways_;              // gateway id -> conn id
    XDeltaOptions delta_options_;
    std::size_t delta_room_ = 256;  // bytes a downlink frame reserves for its delta at first
    std::chrono::steady_clock::time_point next_flush_, next_check_;
    std::unordered_map<std::uint64_t, OwnedPlayer> players_;
    std::unordered_map<std::uint64_t, Loading> loading_;    // player -> its claim in flight
    std::unordered_map<std::uint64_t, Arriving> arriving_;  // player -> its transfer
    std::unordered_map<std::uint64_t, XBuffer<game::Alliance>> alliances_;
    std::unordered_map<std::uint64_t, std::string> alliance_tokens_;
    std::unordered_set<std::uint64_t> alliances_claiming_;
    std::size_t alliances_owned_ = 0;  // alliances this shard serves (loaded or not)
    std::uint64_t next_boot_us_ = 0;   // alliances not loaded: claimed again then
    std::unordered_set<std::uint64_t> dirty_alliances_;
    std::vector<std::uint64_t> save_ids_;  // the save round in progress
    std::size_t save_pos_ = 0;
    std::unordered_map<std::uint64_t, Outgoing> outgoing_;    // player -> its migration in progress (as the source)
    std::unordered_map<std::uint64_t, PendingJoin> joins_;     // player -> its join in progress
    std::uint64_t rebalance_seen_ = 0;                         // the node's rebalance requests this shard has started
    bool rebalancing_ = false;
    std::unordered_set<std::uint64_t> rebalance_tried_;        // players this rebalance tried to move already
    std::size_t detached_ = 0;                                 // players with detached_us set
    XBuffer<game::ConfigTable> config_ = XBuffer<game::ConfigTable>::create(512, grow_to(kConfigLimit));
    XReceiver<XLink::server_peer> peer_rx_{grow_to(kAllianceLimit)};                      // Redis, other nodes
    XReceiver<XLink::from_client> client_rx_{maximum_capacity(kCommandLimit)};  // client commands
    std::vector<std::uint64_t> aligned_;  // a command wire that arrived misaligned, copied (not expected)
    std::string frame_;                   // a small frame body being built
};

// ---- Node: the IO thread and the links ------------------------------------------

class Node {
public:
    explicit Node(Options o) : opt_(std::move(o)) {}

    int run();

    const Options& options() const { return opt_; }
    std::uint32_t id() const { return opt_.node; }
    std::uint32_t nodes() const { return std::uint32_t(opt_.nodes.size()); }
    Writer& writer() { return *writer_; }
    Loader& loader() { return *loader_; }
    // A token no claim of this incarnation used before; a version above
    // every save handed over before.
    std::string new_token() { return OwnerToken{id(), incarnation_, next_claim_.fetch_add(1)}.str(); }
    std::uint64_t next_version() { return next_version_.fetch_add(1); }
    // POST /drain: every player moves to the other nodes, new logins are
    // redirected there. POST /rebalance: a new epoch, each shard moves the
    // players whose home node is another live node there.
    bool draining() const { return draining_.load(); }
    std::uint64_t rebalance_epoch() const { return rebalance_epoch_.load(); }
    // Where a drain sends the player (and its login): its home node when
    // that is another node and up, else the next node up.
    std::optional<std::uint32_t> move_target(std::uint64_t player_id) const {
        const std::uint32_t home = home_node(player_id, nodes());
        if (home != id() && peer_up(home)) return home;
        for (std::uint32_t k = 1; k < nodes(); ++k)
            if (peer_up((id() + k) % nodes())) return (id() + k) % nodes();
        return std::nullopt;
    }
    Shard& shard_of(std::uint64_t entity_id) {
        return *shards_[shard_index(entity_id, nodes(), std::uint32_t(shards_.size()))];
    }
    bool owns_alliance_shard(std::uint64_t alliance_id, const Shard* s) {
        return alliance_node(alliance_id, nodes()) == id() && &shard_of(alliance_id) == s;
    }
    // Any thread: the outgoing link to the node is verified (as of the IO
    // thread's last look, at most 200 ms ago).
    bool peer_up(std::uint32_t node) const { return node < peer_up_.size() && peer_up_[node]->get() == 1; }

    // Any thread: queue a frame on the link to another node; the IO thread
    // writes it.
    void to_node(std::uint32_t node, std::uint8_t type, std::string body) {
        loop_.post([this, node, type, b = std::move(body)] {
            Conn* c = peer_out_[node] ? loop_.find(peer_out_[node]) : nullptr;
            if (c) loop_.send(*c, type, b);
            else std::fprintf(stderr, "node %u: no link to node %u, frame %u dropped\n", id(), node, type);
        });
    }

    Counter logins, creates, migrations_out, migrations_in,
        dropped_downlinks, unknowns, redirects, load_failures, rollbacks, kicks, full, job_failures,
        save_failures, detached_unloads, join_timeouts, logouts, degraded_logins, fenced_entities, transfer_retries,
        transfers_refused, joins_unavailable, migrations_started, migrations_kept, migrations_lost,
        migrations_resolved, migrations_refused, migrations_not_started, config_reloads;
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

private:
    // A link on the IO thread: a node's (either way), or a gateway's until
    // its hello hands it to a shard.
    struct Link {
        enum Kind { unknown, node } kind = unknown;
        std::uint32_t id = 0;
    };

    void on_frame(Conn& c, std::uint8_t type, std::string_view body);
    AdminResponse admin_migrate(const AdminRequest& req);
    AdminResponse admin_reload_config();
    void connect_peers();
    void report();
    void publish();  // the loop thread's state, for the admin thread
    std::string metrics();

    int shutdown();  // the exit status

    Options opt_;
    std::uint64_t incarnation_ = 0;  // from Redis (INCR gs:incarnation), new at every start
    std::atomic<std::uint64_t> next_claim_{1}, next_version_{1};
    std::unique_ptr<Writer> writer_;
    std::unique_ptr<Loader> loader_;
    std::vector<std::unique_ptr<Shard>> shards_;
    std::atomic<bool> draining_{false};
    std::atomic<std::uint64_t> rebalance_epoch_{0};
    std::mutex reload_mutex_;  // one /reload-config at a time
    Loop loop_;
    std::vector<std::uint64_t> peer_out_;                        // node -> outgoing conn id (0: none)
    std::vector<bool> peer_verified_;
    std::vector<Backoff> peer_backoff_;
    std::vector<std::uint64_t> peer_started_us_;
    std::vector<std::unique_ptr<Link>> links_;
    std::uint64_t last_report_us_ = 0;
    std::uint64_t last_commands_ = 0;
    std::uint64_t last_deltas_ = 0;
    AdminServer admin_;
    std::vector<std::unique_ptr<Gauge>> peer_up_;  // node -> 1 while the outgoing link is verified
};

// ---- Shard implementation ----------------------------------------------------------

bool Shard::start(const std::string& config) {
    if (!reload_config(config)) return false;
    for (std::uint64_t aid = 1; aid <= kAllianceCount; ++aid) alliances_owned_ += node_.owns_alliance_shard(aid, this);
    delta_options_.touched_only = true;
    delta_options_.digest = node_.options().delta_digest;
    loop_.on_frame([this](Conn& c, std::uint8_t t, std::string_view b) { on_frame(c, t, b); });
    loop_.on_close([this](Conn& c) { on_close(c); });
    worker_ = std::thread([this] { run(); });
    post([](Shard& s) { s.boot_alliances(); });
    return true;
}

// A frame or job that throws (it should not: the shard uses try_* entry
// points) is logged, counted and dropped; the shard goes on with the next.
template <typename F>
void Shard::run_job(const char* what, F&& f) {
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
    const auto now = Clock::now();
    next_flush_ = now + std::chrono::milliseconds(node_.options().flush_ms);
    next_check_ = now + std::chrono::milliseconds(100);
    loop_.run(std::max(1, std::min(100, node_.options().flush_ms)), [this] { tick(); });
    // Shutdown: every entity is saved and released; the writer writes them
    // out (Node::shutdown). Claims in flight are left: their owner records
    // name an incarnation that a restart replaces. A player being handed
    // over is saved too: if the target moved its owner record already, the
    // save is refused and the target has it; if not, the release makes the
    // target's transfer fail.
    run_job("shutdown save", [&] {
        for (auto& [id, e] : players_)
            if (!save(e, true)) release_only(EntityKind::player, id, e.token);
        for (auto& [aid, a] : alliances_) save_alliance(aid, true);
        if (!arriving_.empty() || !outgoing_.empty())
            std::fprintf(stderr, "node %u: %zu migrations in and %zu out were not finished at shutdown\n", node_.id(),
                         arriving_.size(), outgoing_.size());
    });
}

// Every 100 ms (or --flush-ms, if shorter): detached players, joins, loads,
// transfers, migrations, a drain or a rebalance, alliances not loaded; a save
// round every --flush-ms. A save round in progress takes turns with the
// frames: one slice of up to 2 ms per wakeup.
void Shard::tick() {
    const auto now = Clock::now();
    if (now >= next_check_) {
        run_job("housekeeping", [&] { housekeeping(); });
        next_check_ = now + std::chrono::milliseconds(100);
    }
    if (!saving() && now >= next_flush_) {
        run_job("save round", [&] { start_save_round(); });
        next_flush_ = now + std::chrono::milliseconds(node_.options().flush_ms);
    }
    if (saving()) {
        run_job("save round", [&] { save_slice(); });
        if (saving()) loop_.tick_soon();
    }
}

void Shard::link_gateway(int fd, std::uint32_t gateway, std::string ack, std::string unread) {
    Conn& c = loop_.adopt(fd, Framing::server, kServerFrameLimit);
    auto link = std::make_unique<GatewayLink>();
    link->gateway = gateway;
    c.user = link.get();
    links_.emplace(c.id, std::move(link));
    loop_.send(c, l_ack, ack);
    if (!unread.empty()) {  // nothing comes before the handshake's answer
        std::fprintf(stderr, "node %u shard %u: gateway %u sent frames before its link was verified\n", node_.id(),
                     index_, gateway);
        loop_.close_after_send(c);
        return;
    }
    gateways_[gateway] = c.id;  // a newer link replaces an older one (whose close then detaches nothing)
    gateways_linked.set(std::int64_t(gateways_.size()));
}

void Shard::on_close(Conn& c) {
    auto it = links_.find(c.id);
    if (it == links_.end()) return;
    const std::uint32_t gw = it->second->gateway;
    links_.erase(it);
    auto g = gateways_.find(gw);
    if (g == gateways_.end() || g->second != c.id) return;
    gateways_.erase(g);
    gateways_linked.set(std::int64_t(gateways_.size()));
    std::fprintf(stderr, "node %u shard %u: gateway %u lost, its players detached\n", node_.id(), index_, gw);
    gateway_lost(gw);
}

void Shard::to_gateway(std::uint32_t gateway, std::uint8_t type, std::string_view body) {
    if (Conn* c = gateway_link(gateway)) loop_.send(*c, type, body);
    else node_.dropped_downlinks.add();
}

void Shard::on_frame(Conn& c, std::uint8_t type, std::string_view body) {
    const std::uint32_t gw = static_cast<GatewayLink*>(c.user)->gateway;
    Reader r{body};
    const std::uint64_t pid = r.u64();
    // Every frame of a player comes on the link to its shard; anything else
    // is a gateway that computes shards differently (another --nodes list).
    if (!r.ok || &node_.shard_of(pid) != this) {
        std::fprintf(stderr, "node %u shard %u: gateway %u sent a frame (type %u) for another shard; link closed\n",
                     node_.id(), index_, gw, type);
        loop_.close(c);
        return;
    }
    run_job("frame", [&] {
        switch (type) {
            case l_command: {
                const auto seq = r.u32();
                (void)r.u32();
                if (r.ok) command(pid, gw, seq, r.rest());
                return;
            }
            case l_login: {
                const std::uint8_t flags = r.u8();
                r.uint(3);
                const std::uint32_t floor = r.u32();
                if (r.ok) login(pid, gw, flags, floor);
                return;
            }
            case l_logout: logout(pid, gw); return;
            case l_resync: resync(pid, gw); return;
            case l_migrate: {
                const auto to = r.u32();
                if (r.ok) migrate_out(pid, to, gw);
                return;
            }
            default: loop_.close(c); return;
        }
    });
}

void Shard::housekeeping() {
    const std::uint64_t now = now_us();
    if (detached_) {
        const std::uint64_t grace = std::uint64_t(node_.options().detach_grace_ms) * 1000;
        for (auto it = players_.begin(); it != players_.end();) {
            auto next = std::next(it);
            if (it->second.detached_us && !it->second.migrating && now - it->second.detached_us > grace) {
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
    // Logins waiting for the writer: a player claimed again only after
    // Redis confirmed this node's saves of it (the claim reads the newest).
    for (auto it = loading_.begin(); it != loading_.end();) {
        Loading& w = it->second;
        if (!w.token.empty()) {  // its claim is in flight
            ++it;
        } else if (!node_.writer().unconfirmed(EntityKind::player, it->first)) {
            claim(it->first, w);
            ++it;
        } else if (now - w.since_us > 2'000'000) {
            node_.give_place();
            node_.load_failures.add();
            login_fail(w.login.gateway, it->first, LoginFail::storage_unavailable);
            it = loading_.erase(it);
        } else {
            ++it;
        }
    }
    for (auto& [id, a] : arriving_)
        if (!a.in_flight && now >= a.retry_us) start_transfer(id, a);
    // Migrations with no answer in time, or whose link to the target
    // dropped: Redis decides (migrate.hpp).
    for (auto& [id, m] : outgoing_)
        if (!m.in_flight && now >= m.retry_us && (m.asked || now >= m.deadline_us || !node_.peer_up(m.to)))
            resolve(id, m);
    pump_moves();
    if (alliances_.size() + alliances_claiming_.size() < alliances_owned_ && now >= next_boot_us_) boot_alliances();
}

// Saves and releases the player and drops it from the shard.
void Shard::unload(std::unordered_map<std::uint64_t, OwnedPlayer>::iterator it) {
    if (!save(it->second, true)) release_only(EntityKind::player, it->first, it->second.token);
    drop(it);
}

void Shard::drop(std::unordered_map<std::uint64_t, OwnedPlayer>::iterator it) {
    if (it->second.detached_us) --detached_;
    if (outgoing_.erase(it->first)) outgoing = outgoing_.size();
    joins_.erase(it->first);
    players_.erase(it);
    players = players_.size();
    node_.give_place();
}

// Drops the owner record of a claim that is not used (the save Redis holds
// stays).
void Shard::release_only(EntityKind kind, std::uint64_t id, const std::string& token) {
    SaveItem item;
    item.kind = kind;
    item.release = true;
    item.id = id;
    item.token = token;
    item.version = node_.next_version();
    item.since_us = now_us();
    node_.writer().put(std::move(item));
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

// Claims the alliances of this shard that are not loaded (or being claimed).
void Shard::boot_alliances() {
    for (std::uint64_t aid = 1; aid <= kAllianceCount; ++aid) {
        if (!node_.owns_alliance_shard(aid, this) || alliances_.count(aid) || alliances_claiming_.count(aid)) continue;
        if (node_.writer().unconfirmed(EntityKind::alliance, aid)) continue;  // housekeeping comes back
        const std::string token = node_.new_token();
        alliances_claiming_.insert(aid);
        Loader::Request q;
        q.kind = EntityKind::alliance;
        q.id = aid;
        q.token = token;
        q.done = [this, aid, token](LoadResult r) {
            post([aid, token, r = std::move(r)](Shard& s) { s.alliance_claimed(aid, token, r); });
        };
        node_.loader().submit(std::move(q));
    }
}

void Shard::alliance_claimed(std::uint64_t aid, const std::string& token, LoadResult r) {
    alliances_claiming_.erase(aid);
    if (r.status != LoadResult::claimed || r.images.size() != 1) {
        if (r.status == LoadResult::held)
            std::fprintf(stderr, "node %u: alliance %llu is held by node %u; claimed again in 1 s\n", node_.id(), ull(aid),
                         r.holder);
        next_boot_us_ = now_us() + 1'000'000;
        return;
    }
    auto a = XBuffer<game::Alliance>::try_create(1024, grow_to(kAllianceLimit));
    if (!a) {
        release_only(EntityKind::alliance, aid, token);
        next_boot_us_ = now_us() + 1'000'000;
        return;
    }
    const std::optional<std::string>& saved = r.images[0];
    bool fresh = !saved;
    if (saved && !peer_rx_.reload(*a, *saved)) {
        std::fprintf(stderr, "node %u: save of alliance %llu refused by the receiver; it starts empty\n", node_.id(),
                     ull(aid));
        fresh = true;
    }
    if (fresh) {
        auto root = a->root();
        root.alliance_id() = aid;
        root.name() = "Alliance " + std::to_string(aid);
        root.notice() = std::string("Welcome!");
        dirty_alliances_.insert(aid);
    }
    alliances_.insert_or_assign(aid, std::move(*a));
    alliance_tokens_[aid] = token;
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
        [](PlayerRecord& p) {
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
    to_gateway(gateway, l_login_fail, std::move(body));
}

// The answer (l_login_ok) goes out before the key deltas, so the gateway
// tells the client it is in before the client's first delta.
void Shard::answer_login(OwnedPlayer& e, std::uint64_t player_id, std::uint8_t flags) {
    std::string ok;
    put_u64(ok, player_id);
    put_u32(ok, e.last_seq);
    put_u8(ok, flags);
    ok.append(3, '\0');
    to_gateway(e.gateway, l_login_ok, ok);
    sync(e, player_id, kBoth, (flags & login_rolled_back) ? delta_rolled_back : 0);  // fresh baselines: key deltas
}

void Shard::login(std::uint64_t player_id, std::uint32_t gateway, std::uint8_t request_flags, std::uint32_t seq_floor) {
    // Superseded: the node stops within 200 ms and the gateway logs its
    // sessions in again when the link is back (with the new incarnation).
    if (node_.writer().superseded()) return;
    const LoginRequest req{gateway, request_flags, seq_floor};
    if (auto a = arriving_.find(player_id); a != arriving_.end()) {  // answered when its transfer lands
        a->second.login = req;
        a->second.unload_after = false;
        return;
    }
    if (auto l = loading_.find(player_id); l != loading_.end()) {  // answered when its claim comes back
        Loading& w = l->second;
        if (w.login.gateway != gateway) {  // the newer login wins; the other gateway ends its session
            std::string body;
            put_u64(body, player_id);
            node_.kicks.add();
            to_gateway(w.login.gateway, l_kick, std::move(body));
        }
        w.login = LoginRequest{gateway, request_flags, std::max(w.login.seq_floor, seq_floor)};
        w.cancelled = false;
        return;
    }
    if (OwnedPlayer* slot = find(player_id); slot && slot->migrating) {  // answered when the migration ends
        Outgoing& m = outgoing_.at(player_id);
        if (m.login && m.login->gateway != gateway) {  // the newer login wins; the other gateway ends its session
            std::string body;
            put_u64(body, player_id);
            node_.kicks.add();
            to_gateway(m.login->gateway, l_kick, std::move(body));
        }
        m.login = req;
        m.logout = false;
        return;
    }
    if (OwnedPlayer* slot = find(player_id)) {  // already loaded: this session takes over
        if (slot->gateway != gateway) {  // through another gateway: the old one ends its session
            std::string body;
            put_u64(body, player_id);
            node_.kicks.add();
            to_gateway(slot->gateway, l_kick, std::move(body));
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
        answer_login(*slot, player_id, 0);
        return;
    }
    // Not held here. Draining: the login goes to another node.
    if (node_.draining())
        if (const auto to = node_.move_target(player_id)) {
            node_.redirects.add();
            login_fail(gateway, player_id, LoginFail::redirect, *to);
            return;
        }
    // A claim (and a load) through the loader.
    if (node_.writer().degraded(now_us())) {  // Redis has not taken the saves for too long
        node_.degraded_logins.add();
        login_fail(gateway, player_id, LoginFail::storage_unavailable);
        return;
    }
    if (!node_.take_place()) {
        node_.full.add();
        login_fail(gateway, player_id, LoginFail::full);
        return;
    }
    Loading& w = loading_[player_id];
    w.login = req;
    w.since_us = now_us();
    // A save of it not confirmed yet (it logged out a moment ago): the claim
    // waits for it (housekeeping), so it reads the newest save.
    if (!node_.writer().unconfirmed(EntityKind::player, player_id)) claim(player_id, w);
}

void Shard::claim(std::uint64_t player_id, Loading& w) {
    w.token = node_.new_token();
    Loader::Request q;
    q.kind = EntityKind::player;
    q.id = player_id;
    q.token = w.token;
    q.done = [this, player_id, token = w.token](LoadResult r) {
        post([player_id, token, r = std::move(r)](Shard& s) { s.claimed(player_id, token, r); });
    };
    node_.loader().submit(std::move(q));
}

void Shard::claimed(std::uint64_t player_id, const std::string& token, LoadResult r) {
    auto it = loading_.find(player_id);
    if (it == loading_.end() || it->second.token != token) {  // not waited for any more
        if (r.status == LoadResult::claimed) release_only(EntityKind::player, player_id, token);
        return;
    }
    const Loading w = std::move(it->second);
    loading_.erase(it);
    const std::uint32_t gateway = w.login.gateway;
    if (w.cancelled || r.status != LoadResult::claimed || r.images.size() != 2) {
        node_.give_place();
        if (r.status == LoadResult::claimed) release_only(EntityKind::player, player_id, token);
        if (w.cancelled || node_.writer().superseded()) return;  // superseded: see login()
        if (r.status == LoadResult::held && r.holder != node_.id() && r.holder < node_.nodes()) {
            node_.redirects.add();  // another node holds it: the gateway logs it in there
            login_fail(gateway, player_id, LoginFail::redirect, r.holder);
        } else {
            node_.load_failures.add();
            login_fail(gateway, player_id, LoginFail::storage_unavailable);
        }
        return;
    }
    auto made = make_owned();
    if (!made) {  // no memory for the buffers: the node is full
        node_.give_place();
        node_.full.add();
        release_only(EntityKind::player, player_id, token);
        login_fail(gateway, player_id, LoginFail::full);
        return;
    }
    OwnedPlayer& e = *made;
    std::uint8_t flags = 0;
    if (!r.images[0]) {
        create(e, player_id);
        flags |= login_created;
    } else if (!r.images[1] || !peer_rx_.reload(e.player, *r.images[0]) || !peer_rx_.reload(e.city, *r.images[1])) {
        std::fprintf(stderr, "node %u: save of %llu refused\n", node_.id(), ull(player_id));
        node_.give_place();
        node_.load_failures.add();
        release_only(EntityKind::player, player_id, token);
        login_fail(gateway, player_id, LoginFail::storage_unavailable);
        return;
    }
    // Not held here: whatever the gateway forwarded without an answer may
    // or may not be in the save. last_seq starts at the gateway's floor,
    // so none of it runs now, and the client hears that it did not apply
    // (sequence rule 3).
    flags |= login_rolled_back;
    e.last_seq = w.login.seq_floor;
    if (w.login.flags & login_request_resume) node_.rollbacks.add();  // the client's state went back
    e.gateway = gateway;
    e.token = token;
    OwnedPlayer& slot = players_.insert_or_assign(player_id, std::move(e)).first->second;
    players = players_.size();
    node_.logins.add();
    answer_login(slot, player_id, flags);
}

// A save the owner check refused: if the player (or alliance) is still held
// with that token, another owner has it now and this node gives it up
// without saving. The gateway logs the session in again where it is.
void Shard::fenced(EntityKind kind, std::uint64_t id, const std::string& token) {
    // A superseded node gives everything up at once: it stops (its last
    // saves of these are refused too), and the gateway logs the sessions in
    // again when the link is back.
    if (node_.writer().superseded()) return;
    if (kind == EntityKind::player) {
        auto it = players_.find(id);
        if (it == players_.end() || it->second.token != token) return;  // gone, or claimed again since
        if (it->second.migrating) {  // most likely the target's transfer: Redis decides at once
            outgoing_.at(id).deadline_us = 0;
            return;
        }
        node_.fenced_entities.add();
        std::fprintf(stderr, "node %u: player %llu has another owner in Redis; given up\n", node_.id(), ull(id));
        const std::uint32_t gateway = it->second.gateway;
        drop(it);
        std::string body;
        put_u64(body, id);
        node_.unknowns.add();
        to_gateway(gateway, l_unknown, std::move(body));
        return;
    }
    auto t = alliance_tokens_.find(id);
    if (t == alliance_tokens_.end() || t->second != token) return;
    node_.fenced_entities.add();
    std::fprintf(stderr, "node %u: alliance %llu has another owner in Redis; given up\n", node_.id(), ull(id));
    alliances_.erase(id);
    alliance_tokens_.erase(t);
    dirty_alliances_.erase(id);
    next_boot_us_ = now_us() + 1'000'000;
}

void Shard::logout(std::uint64_t player_id, std::uint32_t gateway) {
    auto it = players_.find(player_id);
    if (it == players_.end()) {
        if (auto l = loading_.find(player_id); l != loading_.end() && l->second.login.gateway == gateway) {
            if (l->second.token.empty()) {  // not claimed yet
                node_.give_place();
                loading_.erase(l);
            } else {
                l->second.cancelled = true;
            }
        }
        if (auto a = arriving_.find(player_id);
            a != arriving_.end() && (a->second.login ? a->second.login->gateway : a->second.e.gateway) == gateway) {
            a->second.unload_after = true;
            a->second.login.reset();
        }
        return;
    }
    if (it->second.migrating) {  // done when the migration ends (here, or by the target)
        Outgoing& m = outgoing_.at(player_id);
        if (m.login && m.login->gateway == gateway) m.login.reset();
        if (it->second.gateway == gateway && !m.login) m.logout = true;
        return;
    }
    if (it->second.gateway != gateway) return;  // another gateway holds the session now
    node_.logouts.add();
    unload(it);
}

void Shard::resync(std::uint64_t player_id, std::uint32_t gateway) {
    OwnedPlayer* e = find(player_id);
    if (!e || e->gateway != gateway) return;
    if (e->migrating) {  // after the migration: here, or the target's key deltas
        outgoing_.at(player_id).resync = true;
        return;
    }
    e->player_base.reset();
    e->city_base.reset();
    sync(*e, player_id, kBoth);  // key deltas, with last_seq
}

bool Shard::save(OwnedPlayer& e, bool release) {
    if (e.player.relayout_advised()) (void)e.player.relayout();
    if (e.city.relayout_advised()) (void)e.city.relayout();
    SaveItem item;
    item.images.resize(2);
    item.id = e.player.read([](const PlayerRecord& p) { return p.player_id; });
    if (!e.player.try_save_verified_into(item.images[0]) || !e.city.try_save_verified_into(item.images[1])) {
        node_.save_failures.add();
        std::fprintf(stderr, "node %u: save of %llu failed\n", node_.id(), ull(item.id));
        return false;  // stays dirty: the next round tries again
    }
    item.kind = EntityKind::player;
    item.release = release;
    item.token = e.token;
    item.version = node_.next_version();
    item.since_us = now_us();
    node_.writer().put(std::move(item));
    e.dirty = false;
    return true;
}

bool Shard::save_alliance(std::uint64_t alliance_id, bool release) {
    auto& a = alliances_.at(alliance_id);
    if (a.relayout_advised()) (void)a.relayout();
    SaveItem item;
    item.images.resize(1);
    if (!a.try_save_verified_into(item.images[0])) {
        node_.save_failures.add();
        return false;
    }
    item.kind = EntityKind::alliance;
    item.release = release;
    item.id = alliance_id;
    item.token = alliance_tokens_[alliance_id];
    item.version = node_.next_version();
    item.since_us = now_us();
    node_.writer().put(std::move(item));
    return true;
}

void Shard::start_save_round() {
    save_ids_.clear();
    save_pos_ = 0;
    for (const auto& [id, e] : players_)
        if (e.dirty) save_ids_.push_back(id);
}

// Up to 2 ms of saves; the round's last slice saves the alliances too. A
// player unloaded or saved since the round started is skipped.
void Shard::save_slice() {
    constexpr std::uint64_t kSliceUs = 2000;
    const std::uint64_t t0 = now_us();
    for (std::size_t n = 0; save_pos_ < save_ids_.size(); ++n) {
        if (n % 16 == 15 && now_us() - t0 >= kSliceUs) return;
        OwnedPlayer* e = find(save_ids_[save_pos_++]);
        if (e && e->dirty) save(*e);
    }
    save_ids_.clear();
    save_pos_ = 0;
    for (auto it = dirty_alliances_.begin(); it != dirty_alliances_.end();) {
        if (!alliances_.count(*it) || save_alliance(*it, false)) it = dirty_alliances_.erase(it);
        else ++it;
    }
}

// l_downlink: u64 player, u8 stream, u8 flags, u16 0, u32 last_seq, delta.
constexpr std::size_t kDownlinkHead = 16;
constexpr std::size_t kDownlinkFlags = 9;

std::optional<Shard::OwnedPlayer> Shard::make_owned() {
    auto p = XBuffer<PlayerRecord>::try_create(1024, grow_to(kPlayerLimit));
    auto c = XBuffer<game::City>::try_create(512, grow_to(kCityLimit));
    if (!p || !c) return std::nullopt;
    return OwnedPlayer(std::move(*p), std::move(*c), node_.options().baseline);
}

// The delta goes straight into the link's send buffer, after the frame's
// header and head. One that does not fit the room reserved is kept by the
// baseline and written by the next call, into enough room.
template <typename T>
std::size_t Shard::write_downlink(Conn& c, std::uint64_t player_id, std::uint32_t last_seq, XBuffer<T>& buffer,
                                  XDeltaBaseline& base, Stream s, std::uint8_t flags) {
    std::size_t room = delta_room_;
    for (;;) {
        const std::size_t at = loop_.begin_frame(c, kDownlinkHead + room);
        if (at == Loop::npos) return Loop::npos;
        auto made = buffer.try_save_delta_into(std::span<char>(c.out.data() + at + kDownlinkHead, room), base,
                                               delta_options_);
        if (!made || *made == 0) {
            loop_.cancel_frame(c);
            if (!made) base.reset();  // no delta: the next one is a key delta from scratch
            return Loop::npos;
        }
        const std::size_t n = *made;
        if (n > room) {
            loop_.cancel_frame(c);
            room = n;
            continue;
        }
        char* body = c.out.data() + at;
        const bool key = (std::uint8_t(body[kDownlinkHead + 3]) & XDELTA_FLAG_KEY) != 0;  // the delta's flags byte
        store_u64(body, player_id);
        body[8] = char(s);
        body[kDownlinkFlags] = char(key ? (flags | delta_key) : (flags & ~delta_rolled_back));
        body[10] = body[11] = 0;
        store_u32(body + 12, last_seq);
        loop_.end_frame(c, l_downlink, kDownlinkHead + n);
        deltas.add();
        delta_bytes.add(n);
        if (key) key_deltas.add();
        return at + kDownlinkFlags;
    }
}

bool Shard::sync(OwnedPlayer& e, std::uint64_t player_id, unsigned streams, std::uint8_t flags, bool ack) {
    Conn* c = gateway_link(e.gateway);
    if (!c) {  // the gateway logs the session in again when its link is back: new baselines then
        node_.dropped_downlinks.add();
        return false;
    }
    std::size_t last = Loop::npos;
    if (streams & kPlayer)
        last = write_downlink(*c, player_id, e.last_seq, e.player, e.player_base, Stream::player, flags);
    if (streams & kCity) {
        const std::size_t at = write_downlink(*c, player_id, e.last_seq, e.city, e.city_base, Stream::city, flags);
        if (at != Loop::npos) last = at;
    }
    if (last == Loop::npos) return false;
    if (ack) c->out[last] = char(std::uint8_t(c->out[last]) | delta_ack);  // the command's last delta acknowledges it
    return true;
}

void Shard::result(std::uint32_t gateway, std::uint64_t player_id, std::uint32_t seq, Result r) {
    frame_.clear();
    put_u64(frame_, player_id);
    put_u32(frame_, seq);
    put_u8(frame_, std::uint8_t(r));
    frame_.append(3, '\0');
    results[std::size_t(r)].add();
    to_gateway(gateway, l_result, frame_);
}

bool Shard::refuse(const char*) {
    refused.add();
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
    if (e.player.read([](const PlayerRecord& p) { return p.gold; }) < cost) return refuse("gold");
    // The rules touch what they change (deltas with touched_only).
    e.player.edit([&](PlayerRecord& p) { e.player.touch_set(p.gold, p.gold - cost); });
    e.city.edit(
        [&](game::City& c) {
            if (auto it = c.buildings.find(building); it != c.buildings.end()) {
                e.city.touch_set(it->second, level + 1);
            } else {  // a new entry moves the others
                c.buildings[building] = level + 1;
                e.city.touch(c.buildings);
            }
            if (game::Building(building) == game::Building::town_hall) e.city.touch_set(c.level, level + 1);
        },
        64);
    return true;
}

bool Shard::rename(OwnedPlayer& e, std::string_view name) {
    if (name.empty() || name.size() > 16) return refuse("name length");
    for (char ch : name)
        if (ch < 0x20 || ch > 0x7E) return refuse("name characters");
    e.player.edit(
        [&](PlayerRecord& p) {
            p.name.assign(name);
            e.player.touch(p.name);
        },
        64);
    return true;
}

// The command's wire is read in place, in the link's receive buffer: every
// server frame body starts 8-byte aligned there (net.hpp), and the wire
// follows a 16-byte head.
void Shard::command(std::uint64_t player_id, std::uint32_t gateway, std::uint32_t seq, std::string_view wire) {
    OwnedPlayer* e = find(player_id);
    if (!e) {
        // Sequence rule 5: never forwarded. Loading or arriving: answered
        // soon. Otherwise the gateway logs the session in again (a command
        // sent just before the gateway heard l_moved: it has moved on, and
        // drops the l_unknown).
        result(gateway, player_id, seq, Result::retry_later);
        if (!loading_.count(player_id) && !arriving_.count(player_id)) {
            std::string body;
            put_u64(body, player_id);
            node_.unknowns.add();
            to_gateway(gateway, l_unknown, std::move(body));
        }
        return;
    }
    if (e->migrating) {  // its state is on its way to the target: not run here
        result(gateway, player_id, seq, Result::retry_later);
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
    commands.add();
    const auto t0 = Clock::now();
    struct Timer {
        LocalCounter& ns;
        Clock::time_point t0;
        ~Timer() {
            ns.add(std::uint64_t(std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now() - t0).count()));
        }
    } timer{command_ns, t0};
    // The client's bytes: bounds tier, const access, values checked below.
    std::span<const std::byte> bytes(reinterpret_cast<const std::byte*>(wire.data()), wire.size());
    if (reinterpret_cast<std::uintptr_t>(wire.data()) % 8 != 0) [[unlikely]] {  // not expected: copied, aligned
        aligned_.assign((wire.size() + 7) / 8, 0);
        std::memcpy(aligned_.data(), wire.data(), wire.size());
        bytes = std::span<const std::byte>(reinterpret_cast<const std::byte*>(aligned_.data()), wire.size());
    }
    auto v = client_rx_.view<game::Command>(bytes);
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
    bool ran = true;
    unsigned changed = 0;  // the streams the command changed: only theirs get a delta
    switch (game::CommandKind(c.kind)) {
        case game::CommandKind::collect: {
            const std::int32_t farm = building_level(*e, game::Building::farm);
            XBuffer<PlayerRecord>& pb = e->player;
            pb.edit([&](PlayerRecord& p) {
                pb.touch_set(p.gold, p.gold + 100);
                pb.touch_set(p.food, p.food + 50 * farm);
#ifndef GS_LOGIC_V1
                if (p.vip_level < kMaxVipLevel) pb.touch_set(p.vip_level, p.vip_level + 1);
#endif
            });
            if (node_.options().profile == NewPlayerProfile::slg) collect_item(pb);
            changed = kPlayer;
            break;
        }
        case game::CommandKind::upgrade_building:
            ran = upgrade(*e, c.target);
            changed = ran ? kBoth : 0;
            break;
        case game::CommandKind::rename:
            ran = rename(*e, c.text.view());
            changed = ran ? kPlayer : 0;
            break;
        case game::CommandKind::join_alliance: {
            const auto aid = std::uint64_t(c.arg);
            const std::uint64_t now_in = e->player.read([](const PlayerRecord& p) { return p.alliance_id; });
            if (aid == 0 || aid > kAllianceCount || (now_in != 0 && now_in != aid)) {
                ran = refuse("alliance");
                break;
            }
            if (now_in == aid) break;  // a member already (a join again after a timeout): done, nothing changes
            const std::uint32_t an = alliance_node(aid, node_.nodes());
            // One join at a time; and an alliance whose node is down (it
            // restarts, its alliances load again) does not answer: neither
            // runs.
            if (joins_.count(player_id) || (an != node_.id() && !node_.peer_up(an))) {
                if (!joins_.count(player_id)) node_.joins_unavailable.add();
                result(gateway, player_id, seq, Result::retry_later);
                return;
            }
            // Answered when the alliance answers: the ack on the delta that
            // sets alliance_id, `accepted` when it is full, `retry_later`
            // after --join-timeout-ms.
            joins_[player_id] = PendingJoin{
                seq, gateway, now_us() + std::uint64_t(node_.options().join_timeout_ms) * 1000};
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
    if (!changed || !sync(*e, player_id, changed, 0, true)) result(gateway, player_id, seq, Result::accepted);
}

// Idempotent: a member already is admitted again, so a join retried after a
// crash or a timeout converges.
void Shard::add_member(std::uint64_t alliance_id, std::uint64_t player_id, std::uint32_t reply_node) {
    bool admitted = false;
    std::uint64_t result = kJoinUnavailable;  // not loaded now (its claim is in flight or failed)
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
        result = admitted ? alliance_id : 0;
    }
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
    // Gone, or being handed over (its join was answered retry_later then):
    // a join again converges, add_member is idempotent.
    OwnedPlayer* e = find(player_id);
    if (!e || e->migrating) return;
    if (alliance_id == kJoinUnavailable) {  // the alliance is not loaded: the join did not run
        if (auto j = joins_.find(player_id); j != joins_.end()) {
            node_.joins_unavailable.add();
            result(j->second.gateway, player_id, j->second.seq, Result::retry_later);
            joins_.erase(j);
        }
        return;
    }
    bool changed = false;
    if (alliance_id != 0 && e->player.read([](const PlayerRecord& p) { return p.alliance_id; }) == 0) {
        e->player.edit([&](PlayerRecord& p) { e->player.touch_set(p.alliance_id, alliance_id); });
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
        if (changed) sync(e, player_id, kPlayer);
        return;
    }
    const PendingJoin pj = j->second;
    joins_.erase(j);
    const bool ack = changed && pj.seq == e.last_seq && pj.gateway == e.gateway;
    const bool sent = changed && sync(e, player_id, kPlayer, 0, ack);
    if (!ack || !sent) result(pj.gateway, player_id, pj.seq, Result::accepted);
}

// ---- Migration: the source side ------------------------------------------------------

// The player stays here, marked migrating, until the target answers or Redis
// decides. Not for a detached player (no gateway to follow it) or without a
// verified link to the target.
bool Shard::start_migration(std::uint64_t player_id, OwnedPlayer& e, std::uint32_t to) {
    if (e.migrating || e.detached_us || to == node_.id() || to >= node_.nodes() || !node_.peer_up(to)) return false;
    MigrateFrame f;
    if (!e.player.try_save_verified_into(f.player_wire) || !e.city.try_save_verified_into(f.city_wire)) {
        node_.save_failures.add();
        return false;  // it stays here
    }
    if (auto j = joins_.find(player_id); j != joins_.end()) {  // not known to have run; a join again converges
        result(j->second.gateway, player_id, j->second.seq, Result::retry_later);
        joins_.erase(j);
    }
    f.player = player_id;
    f.migration = node_.next_version();
    f.from_node = node_.id();
    f.gateway = e.gateway;
    f.last_seq = e.last_seq;
    f.token = e.token;  // the target moves the owner record from it (transfer)
    Outgoing& m = outgoing_[player_id];
    m = Outgoing{};
    m.id = f.migration;
    m.to = to;
    m.deadline_us = now_us() + kMigrateTimeoutUs;
    outgoing = outgoing_.size();
    e.migrating = true;
    node_.migrations_started.add();
    node_.to_node(to, n_migrate, encode_migrate(f));
    return true;
}

void Shard::migrate_out(std::uint64_t player_id, std::uint32_t to, std::uint32_t gateway) {
    OwnedPlayer* e = find(player_id);
    if (!e || (gateway != kAnyGateway && e->gateway != gateway)) return;
    if (!start_migration(player_id, *e, to)) node_.migrations_not_started.add();
}

std::size_t Shard::migrate_some(std::uint32_t to, std::size_t count) {
    std::size_t started = 0;
    for (auto& [id, e] : players_) {
        if (started >= count) break;
        started += start_migration(id, e, to);
    }
    return started;
}

void Shard::migrate_acked(const MigrateAck& a) {
    auto m = outgoing_.find(a.player);
    // Another attempt's answer, or Redis decides this one (its answer wins).
    if (m == outgoing_.end() || m->second.id != a.migration || m->second.asked) return;
    finish_out(a.player, a.ok ? MigrationOutcome::moved : MigrationOutcome::kept);
}

// No answer in time, or the link to the target dropped: the owner record
// moves from the player's token to a new token of this node (the transfer
// script). If the target moved it first, Redis says so; if not, the target's
// transfer can no longer succeed.
void Shard::resolve(std::uint64_t player_id, Outgoing& m) {
    OwnedPlayer* e = find(player_id);
    if (!e) return;
    if (!m.asked) node_.migrations_resolved.add();
    m.asked = true;
    m.in_flight = true;
    if (m.new_token.empty()) m.new_token = node_.new_token();  // the same one when Redis is asked again
    Loader::Request q;
    q.op = Loader::Request::transfer;
    q.kind = EntityKind::player;
    q.id = player_id;
    q.token = m.new_token;
    q.from_token = e->token;
    q.done = [this, player_id, mig = m.id](LoadResult r) {
        post([player_id, mig, r = std::move(r)](Shard& s) { s.resolved(player_id, mig, r); });
    };
    node_.loader().submit(std::move(q));
}

void Shard::resolved(std::uint64_t player_id, std::uint64_t migration, const LoadResult& r) {
    auto mit = outgoing_.find(player_id);
    if (mit == outgoing_.end() || mit->second.id != migration) return;
    Outgoing& m = mit->second;
    m.in_flight = false;
    const MigrationOutcome how = resolve_outcome(r, m.to);
    if (how == MigrationOutcome::retry) {  // Redis did not answer: again in 500 ms (commands keep getting retry_later)
        m.retry_us = now_us() + 500'000;
        return;
    }
    const std::string token = m.new_token;
    if (how == MigrationOutcome::lost)
        std::fprintf(stderr, "node %u: player %llu: after its migration Redis names %s as its owner; given up\n",
                     node_.id(), ull(player_id), r.prev_owner.empty() ? "nobody" : r.prev_owner.c_str());
    finish_out(player_id, how, how == MigrationOutcome::kept ? &token : nullptr);
}

void Shard::finish_out(std::uint64_t player_id, MigrationOutcome how, const std::string* new_token) {
    auto mit = outgoing_.find(player_id);
    if (mit == outgoing_.end()) return;
    const Outgoing m = std::move(mit->second);
    outgoing_.erase(mit);
    outgoing = outgoing_.size();
    auto it = players_.find(player_id);
    if (it == players_.end()) return;
    OwnedPlayer& e = it->second;
    e.migrating = false;
    const std::uint32_t gateway = e.gateway;
    if (how == MigrationOutcome::moved) {
        // The target holds it. The gateway hears it from both ends: this
        // l_moved comes before any l_unknown this node sends for it.
        node_.migrations_out.add();
        drop(it);
        to_gateway(gateway, l_moved, encode_moved(player_id, m.to, node_.id()));
        if (m.login) {
            node_.redirects.add();
            login_fail(m.login->gateway, player_id, LoginFail::redirect, m.to);
        }
        return;
    }
    if (how == MigrationOutcome::lost) {
        node_.migrations_lost.add();
        drop(it);
        std::string body;
        put_u64(body, player_id);
        node_.unknowns.add();
        to_gateway(gateway, l_unknown, std::move(body));
        if (m.login) login(player_id, m.login->gateway, m.login->flags, m.login->seq_floor);
        return;
    }
    // Kept: served here again. A save made meanwhile may have been refused
    // (after a re-key) or not confirmed: the next round saves it again.
    node_.migrations_kept.add();
    if (new_token) e.token = *new_token;
    e.dirty = true;
    e.next_move_us = now_us() + 1'000'000;  // a drain tries again later
    if (m.login) {
        login(player_id, m.login->gateway, m.login->flags, m.login->seq_floor);
    } else if (m.logout) {
        node_.logouts.add();
        unload(it);
    } else if (m.resync) {
        resync(player_id, gateway);
    }
}

// Drain: every player goes (a detached one is saved and unloaded instead).
// Rebalance: each player whose home is another live node goes there, once
// per request.
void Shard::pump_moves() {
    if (const std::uint64_t epoch = node_.rebalance_epoch(); epoch != rebalance_seen_) {
        rebalance_seen_ = epoch;
        rebalancing_ = true;
        rebalance_tried_.clear();
    }
    const bool drain = node_.draining();
    if ((!drain && !rebalancing_) || node_.writer().superseded()) return;
    const std::uint64_t now = now_us();
    bool full = false;
    for (auto it = players_.begin(); it != players_.end();) {
        if (outgoing_.size() >= kMaxOutgoing) {
            full = true;
            break;
        }
        auto next = std::next(it);
        const std::uint64_t id = it->first;
        OwnedPlayer& e = it->second;
        if (!e.migrating && drain && e.detached_us) {
            unload(it);
        } else if (!e.migrating && drain && now >= e.next_move_us) {
            const auto to = node_.move_target(id);
            if (to && !start_migration(id, e, *to)) e.next_move_us = now + 1'000'000;
        } else if (!e.migrating && !drain) {
            const std::uint32_t home = home_node(id, node_.nodes());
            if (home != node_.id() && node_.peer_up(home) && rebalance_tried_.insert(id).second)
                start_migration(id, e, home);
        }
        it = next;
    }
    if (!drain && !full) {  // every player looked at
        rebalancing_ = false;
        rebalance_tried_.clear();
    }
}

// ---- Migration: the target side ------------------------------------------------------

void Shard::ack_migration(std::uint32_t node, std::uint64_t player_id, std::uint64_t migration, bool ok) {
    node_.to_node(node, n_migrate_ack, encode_migrate_ack(MigrateAck{player_id, migration, ok}));
}

// Loads both images and moves the owner record here (transfer); the
// gateway hears nothing until that succeeded.
void Shard::migrate_in(const MigrateFrame& f) {
    auto refuse_in = [&](const char* why) {
        std::fprintf(stderr, "node %u: migration of %llu from node %u refused: %s\n", node_.id(), ull(f.player),
                     f.from_node, why);
        node_.migrations_refused.add();
        ack_migration(f.from_node, f.player, f.migration, false);
    };
    if (node_.writer().superseded()) return;  // stopping: the source asks Redis
    if (node_.draining()) return refuse_in("this node is draining");
    if (players_.count(f.player) || loading_.count(f.player) || arriving_.count(f.player))
        return refuse_in("the player is here already, or loading");
    auto made = make_owned();
    if (!made) return refuse_in("no memory for the buffers");
    if (!peer_rx_.reload(made->player, f.player_wire) || !peer_rx_.reload(made->city, f.city_wire))
        return refuse_in("the receiver refused its images");
    node_.players_total.fetch_add(1);  // a migration is admitted over --max-players
    made->gateway = f.gateway;
    made->last_seq = f.last_seq;
    // Dirty whatever the source said: a save of the source not confirmed
    // by Redis before the transfer is refused after it.
    made->dirty = true;
    made->token = node_.new_token();
    Arriving& a = arriving_.emplace(f.player, Arriving(std::move(*made))).first->second;
    a.from_token = f.token;
    a.from_node = f.from_node;
    a.migration = f.migration;
    start_transfer(f.player, a);
}

void Shard::start_transfer(std::uint64_t player_id, Arriving& a) {
    a.in_flight = true;
    Loader::Request q;
    q.op = Loader::Request::transfer;
    q.kind = EntityKind::player;
    q.id = player_id;
    q.token = a.e.token;
    q.from_token = a.from_token;
    q.done = [this, player_id, token = a.e.token](LoadResult r) {
        post([player_id, token, r = std::move(r)](Shard& s) { s.transferred(player_id, token, r); });
    };
    node_.loader().submit(std::move(q));
}

void Shard::transferred(std::uint64_t player_id, const std::string& token, LoadResult r) {
    auto it = arriving_.find(player_id);
    if (it == arriving_.end() || it->second.e.token != token) return;
    Arriving& a = it->second;
    a.in_flight = false;
    // Redis did not answer: again in 1 s. The source meanwhile asks Redis
    // too, after 2 s; whichever reaches it first decides.
    if (r.status == LoadResult::failed) {
        node_.transfer_retries.add();
        a.retry_us = now_us() + 1'000'000;
        return;
    }
    const std::uint32_t from = a.from_node;
    const std::uint64_t migration = a.migration;
    const std::optional<LoginRequest> login = a.login;
    if (r.status == LoadResult::held) {  // not the source's: the source keeps serving it, or asked Redis already
        std::fprintf(stderr, "node %u: migration of %llu refused: its owner is %s, not the source\n", node_.id(),
                     ull(player_id), r.prev_owner.empty() ? "nobody" : r.prev_owner.c_str());
        node_.transfers_refused.add();
        node_.give_place();
        arriving_.erase(it);
        ack_migration(from, player_id, migration, false);
        if (login) this->login(player_id, login->gateway, login->flags, login->seq_floor);  // a claim: redirect
        return;
    }
    const bool unload_after = a.unload_after;
    auto pit = players_.insert_or_assign(player_id, std::move(a.e)).first;
    arriving_.erase(it);
    players = players_.size();
    node_.migrations_in.add();
    OwnedPlayer& e = pit->second;
    ack_migration(from, player_id, migration, true);
    if (!gateway_link(e.gateway)) {  // its gateway's link dropped meanwhile: the grace period starts now
        e.detached_us = now_us();
        ++detached_;
    }
    // The gateway routes the session here from now on; then key deltas
    // (new baselines) with last_seq.
    to_gateway(e.gateway, l_moved, encode_moved(player_id, node_.id(), from));
    if (unload_after) {
        unload(pit);
    } else if (login) {
        this->login(player_id, login->gateway, login->flags, login->seq_floor);  // takes over: key deltas
    } else {
        sync(e, player_id, kBoth);
    }
}

bool Shard::reload_config(const std::string& wire) {
    const Clock::time_point start = Clock::now();
    auto t = XBuffer<game::ConfigTable>::try_create(512, grow_to(kConfigLimit));
    if (!t || !peer_rx_.reload(*t, wire)) return false;
    config_ = std::move(*t);
    config_version.set(std::int64_t(config_.read([](const game::ConfigTable& c) { return c.version; })));
    config_reload_ns.set(std::int64_t(std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now() - start).count()));
    return true;
}

// ---- Node implementation ----------------------------------------------------------

void Node::on_frame(Conn& c, std::uint8_t type, std::string_view body) {
    Link& link = *static_cast<Link*>(c.user);
    Reader r{body};
    // Handshakes: the first frame of every incoming link. A gateway's names
    // the shard the link is for: the link moves to that shard's loop, which
    // answers it.
    if (type == l_hello || type == n_hello) {
        const std::uint32_t peer_id = r.u32();
        const std::uint32_t shard = r.u32();  // l_hello: the shard; n_hello: 0
        const std::string hello(r.rest());
        std::string ack, reply;
        bool accepted;
        if (type == l_hello) {
            accepted = accept_schema_hello<PlayerRecord, game::City, game::Command>(hello, ack, "logic").accepted();
        } else {
            accepted = accept_schema_hello<PlayerRecord, game::City, game::Alliance>(hello, ack, "logic").accepted();
        }
        put_u32(reply, id());
        if (type == l_hello) {  // the gateway learns the shard count and sees a restart in the incarnation
            put_u32(reply, std::uint32_t(shards_.size()));
            put_u64(reply, incarnation_);
        } else {
            put_u32(reply, 0);
        }
        reply += ack;
        if (!r.ok || !accepted || (type == l_hello && shard >= shards_.size())) {
            std::fprintf(stderr, "node %u: link refused\n", id());
            loop_.send(c, type == l_hello ? l_ack : n_ack, reply);
            loop_.close_after_send(c);
            return;
        }
        if (type == l_hello) {
            Shard* to = shards_[shard].get();
            loop_.release(c, [to, peer_id, reply = std::move(reply)](int fd, std::string unread) mutable {
                to->post([fd, peer_id, reply = std::move(reply), unread = std::move(unread)](Shard& s) mutable {
                    s.link_gateway(fd, peer_id, std::move(reply), std::move(unread));
                });
            });
            std::fprintf(stderr, "node %u: gateway %u connected (shard %u)\n", id(), peer_id, shard);
            return;
        }
        loop_.send(c, n_ack, reply);
        link.kind = Link::node;
        link.id = peer_id;
        return;
    }
    if (type == n_ack) {  // on our outgoing link to another node
        const std::uint32_t peer = r.u32();
        (void)r.u32();
        const bool ok = r.ok && peer < nodes() &&
                        bool(read_schema_ack<PlayerRecord, game::City, game::Alliance>(std::string(r.rest())));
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
            MigrateFrame f;
            if (!decode_migrate(body, f) || f.from_node >= nodes() || f.from_node == id()) break;
            const std::uint64_t pid = f.player;
            shard_of(pid).post([f = std::move(f)](Shard& s) { s.migrate_in(f); });
            break;
        }
        case n_migrate_ack: {
            MigrateAck a;
            if (decode_migrate_ack(body, a)) shard_of(a.player).post([a](Shard& s) { s.migrate_acked(a); });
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
        hello += make_schema_hello<PlayerRecord, game::City, game::Alliance>("node-" + std::to_string(id()),
                                                                              XSchemaRole::server);
        loop_.send(c, n_hello, hello);
    }
}

void Node::publish() {
    for (std::uint32_t j = 0; j < nodes(); ++j)
        peer_up_[j]->set(j != id() && peer_out_[j] && peer_verified_[j] && loop_.find(peer_out_[j]) ? 1 : 0);
}

std::string Node::metrics() {
    PromText m;
    const std::string node_label = PromText::label("node", std::to_string(id()));
    std::uint64_t key_deltas = 0, refused = 0, command_ns = 0, results[kResultCodes] = {};
    std::int64_t gateways = -1;  // linked to every shard
    for (std::size_t i = 0; i < shards_.size(); ++i) {
        const Shard& s = *shards_[i];
        const std::string l = node_label + "," + PromText::label("shard", std::to_string(i));
        m.gauge("gs_node_players", "Players loaded on the shard.", double(s.players.load()), l);
        m.counter("gs_node_commands_total", "Client commands the shard handled.", double(s.commands.get()), l);
        m.counter("gs_node_deltas_total", "Deltas the shard wrote for clients.", double(s.deltas.get()), l);
        m.counter("gs_node_delta_bytes_total", "Bytes of the deltas the shard wrote.", double(s.delta_bytes.get()), l);
        m.gauge("gs_node_shard_queue_depth", "Jobs posted to the shard's loop and not run yet (storage answers, "
                "joins, migrations).", double(s.queue_depth.get()), l);
        m.gauge("gs_node_shard_max_stall_seconds",
                "The longest wakeup of the shard's loop since start (frames, jobs, a save slice): how long a frame "
                "could wait.", double(s.max_stall_us()) / 1e6, l);
        m.gauge("gs_node_shard_pending_out_bytes", "Bytes queued on the shard's gateway links and not yet written.",
                double(s.pending_out()), l);
        m.gauge("gs_node_shard_gateways", "Gateways with a link to the shard.", double(s.gateways_linked.get()), l);
        m.gauge("gs_node_config_version", "The version of the configuration table the shard uses.",
                double(s.config_version.get()), l);
        m.gauge("gs_node_shard_config_reload_seconds",
                "How long the shard's loop took to take the last configuration table (POST /reload-config): what "
                "the reload added to one wakeup.", double(s.config_reload_ns.get()) / 1e9, l);
        key_deltas += s.key_deltas.get();
        refused += s.refused.get();
        command_ns += s.command_ns.get();
        for (std::size_t k = 0; k < kResultCodes; ++k) results[k] += s.results[k].get();
        gateways = gateways < 0 ? s.gateways_linked.get() : std::min(gateways, s.gateways_linked.get());
    }
    m.gauge("gs_node_players_total", "Players loaded on the node (all shards).", double(players_total.load()), node_label);
    m.counter("gs_node_logins_total", "Logins (players loaded or created).", double(logins.get()), node_label);
    m.counter("gs_node_logouts_total", "Players unloaded at their gateway's l_logout.", double(logouts.get()), node_label);
    m.counter("gs_node_kicks_total", "Sessions taken over through another gateway (l_kick sent).", double(kicks.get()),
              node_label);
    m.counter("gs_node_full_total", "Logins refused: --max-players reached (or no memory for the buffers).",
              double(full.get()), node_label);
    m.counter("gs_node_detached_unloads_total", "Players unloaded after their gateway link stayed down for the grace period.",
              double(detached_unloads.get()), node_label);
    m.counter("gs_node_join_timeouts_total", "Alliance joins answered retry_later after --join-timeout-ms.",
              double(join_timeouts.get()), node_label);
    m.counter("gs_node_job_failures_total", "Shard jobs that threw and were dropped.", double(job_failures.get()),
              node_label);
    m.counter("gs_node_save_failures_total", "Entities that could not be written out (kept dirty).",
              double(save_failures.get()), node_label);
    m.counter("gs_node_creates_total", "New players created.", double(creates.get()), node_label);
    m.counter("gs_node_refused_total", "Commands refused (bounds check, session, game rules).", double(refused),
              node_label);
    m.counter("gs_node_key_deltas_total", "Key deltas written.", double(key_deltas), node_label);
    m.counter("gs_node_dropped_downlinks_total", "Downlinks for a gateway with no link.", double(dropped_downlinks.get()),
              node_label);
    std::uint64_t outgoing = 0;
    for (const auto& s : shards_) outgoing += s->outgoing.load();
    m.counter("gs_node_migrations_started_total", "Migrations this node started as the source (n_migrate sent).",
              double(migrations_started.get()), node_label);
    m.counter("gs_node_migrations_out_total", "Players handed to another node: the target took them over.",
              double(migrations_out.get()), node_label);
    m.counter("gs_node_migrations_in_total", "Players taken over from another node.", double(migrations_in.get()),
              node_label);
    m.counter("gs_node_migrations_kept_total",
              "Migrations that ended with the player served here again (the target refused, or Redis kept it here).",
              double(migrations_kept.get()), node_label);
    m.counter("gs_node_migrations_lost_total", "Migrations after which Redis named neither node: the player was given up.",
              double(migrations_lost.get()), node_label);
    m.counter("gs_node_migrations_resolved_total",
              "Migrations with no answer within 2 s or whose link dropped: Redis decided.",
              double(migrations_resolved.get()), node_label);
    m.counter("gs_node_migrations_refused_total", "Migrations to this node it refused (n_migrate_ack fail).",
              double(migrations_refused.get()), node_label);
    m.counter("gs_node_migrations_not_started_total",
              "Migrations asked for that did not start (no verified link to the target, detached, or in one already).",
              double(migrations_not_started.get()), node_label);
    m.gauge("gs_node_migrations_in_progress", "Players this node is handing over now (no answer yet).",
            double(outgoing), node_label);
    m.gauge("gs_node_draining", "1 after POST /drain: players move to the other nodes, logins are redirected.",
            draining_.load() ? 1.0 : 0.0, node_label);
    m.counter("gs_node_config_reloads_total", "Configuration tables taken by every shard (POST /reload-config).",
              double(config_reloads.get()), node_label);
    for (std::size_t i = 0; i < kResultCodes; ++i)
        m.counter("gs_node_results_total", "Command results sent as l_result (acks travel on deltas), by code.",
                  double(results[i]), node_label + "," + PromText::label("code", result_name(Result(i))));
    m.counter("gs_node_unknown_total", "Commands for a player this node does not hold, and players given up (l_unknown sent).",
              double(unknowns.get()), node_label);
    m.counter("gs_node_redirects_total",
              "Logins answered redirect: another node holds the player, or this node is draining.",
              double(redirects.get()), node_label);
    m.counter("gs_node_load_failures_total", "Logins refused: the player could not be loaded.",
              double(load_failures.get()), node_label);
    m.counter("gs_node_rollbacks_total", "Resumed sessions whose player had to be loaded again (rolled_back).",
              double(rollbacks.get()), node_label);
    m.counter("gs_node_command_seconds_total", "Shard time spent in commands.", double(command_ns) / 1e9, node_label);
    m.gauge("gs_node_gateways", "Gateways with a link to every shard of this node.", double(std::max<std::int64_t>(0, gateways)),
            node_label);
    for (std::uint32_t j = 0; j < nodes(); ++j) {
        if (j == id()) continue;
        m.gauge("gs_node_peer_up", "1 while the link to the other node is verified.", double(peer_up_[j]->get()),
                node_label + "," + PromText::label("peer", std::to_string(j)));
    }
    const Writer& w = *writer_;
    const Loader& ld = *loader_;
    const std::uint64_t now = now_us();
    m.gauge("gs_node_incarnation", "This start's incarnation (gs:incarnation in Redis).", double(incarnation_), node_label);
    m.counter("gs_node_degraded_logins_total", "Logins refused with storage_unavailable while the node was degraded.",
              double(degraded_logins.get()), node_label);
    m.counter("gs_node_fenced_total", "Entities given up: a save found another owner in Redis.",
              double(fenced_entities.get()), node_label);
    m.counter("gs_node_transfer_retries_total", "Migrations whose transfer Redis did not answer (tried again).",
              double(transfer_retries.get()), node_label);
    m.counter("gs_node_transfers_refused_total", "Migrations whose source did not own the player in Redis.",
              double(transfers_refused.get()), node_label);
    m.counter("gs_node_joins_unavailable_total", "Alliance joins answered retry_later: the alliance was not loaded.",
              double(joins_unavailable.get()), node_label);
    m.counter("gs_storage_writes_total", "Saves Redis confirmed.", double(w.writes.get()), node_label);
    m.counter("gs_storage_write_bytes_total", "Bytes of the saves Redis confirmed.", double(w.bytes.get()), node_label);
    m.counter("gs_storage_batches_total", "Pipelined save rounds that wrote something.", double(w.batches.get()),
              node_label);
    m.counter("gs_storage_failures_total", "Save rounds that failed (the saves wait in the backlog).",
              double(w.failures.get()), node_label);
    m.counter("gs_storage_refused_total", "Saves the owner check refused: another owner has the entity.",
              double(w.refused.get()), node_label);
    m.counter("gs_storage_stale_total", "Saves older than the one Redis holds (sent before a timeout): not written.",
              double(w.stale.get()), node_label);
    m.counter("gs_storage_reconnects_total", "Connections to Redis made again (writer and loaders).",
              double(w.reconnects.get() + ld.reconnects.get()), node_label);
    m.gauge("gs_storage_backlog_entities", "Saves not yet confirmed by Redis (at most one per entity).",
            double(w.backlog_entities.get()), node_label);
    m.gauge("gs_storage_backlog_bytes", "Bytes of the saves not yet confirmed.", double(w.backlog_bytes.get()), node_label);
    m.gauge("gs_storage_backlog_age_seconds", "How long the oldest change not confirmed by Redis has waited.",
            double(w.oldest_age_us(now)) / 1e6, node_label);
    m.gauge("gs_storage_degraded", "1 while the oldest change has waited over 5 x --flush-ms: new logins are refused.",
            w.degraded(now) ? 1.0 : 0.0, node_label);
    m.counter("gs_storage_claims_total", "Claims (a load and the owner record in one script).", double(ld.claims.get()),
              node_label);
    m.counter("gs_storage_transfers_total", "Owner records moved for migrations.", double(ld.transfers.get()), node_label);
    m.counter("gs_storage_load_round_trips_total", "Pipelined claim rounds.", double(ld.round_trips.get()), node_label);
    m.counter("gs_storage_load_failures_total", "Claim rounds Redis did not answer.", double(ld.failures.get()),
              node_label);
    m.gauge("gs_storage_load_queue", "Claims and transfers waiting for a loader thread.", double(ld.queued.get()),
            node_label);
    m.gauge("gs_loop_max_stall_seconds", "The longest IO loop iteration since start (links to the other nodes).",
            double(loop_.max_stall_us()) / 1e6, node_label);
    m.gauge("gs_loop_pending_out_bytes", "Bytes queued on the IO loop's links (to the other nodes) and not yet written.",
            double(loop_.pending_out()), node_label);
    m.gauge("gs_loop_connections", "Open connections of the IO loop (the other nodes, gateway links before their hello).",
            double(loop_.open_connections()), node_label);
    // The library's slot storage, process-wide: its chunks stay mapped and free slots are kept for
    // reuse, so a node's memory after its first intake of migrated players is a high-water mark.
    const XSlotStorageStats slots = slot_storage_stats();
    m.gauge("gs_slot_chunks", "4 MiB chunks mapped by the library's slot storage (never unmapped).",
            double(slots.chunks), node_label);
    m.gauge("gs_slot_carved_bytes", "Bytes of those chunks handed out as slots so far.", double(slots.carved_bytes),
            node_label);
    m.gauge("gs_slot_free_slots", "Free slots kept for reuse in the slot storage's global lists.",
            double(slots.global_free_slots), node_label);
    m.gauge("gs_slot_free_dirty_bytes",
            "Dirtied bytes of those free slots; pages above XBUFFER_SLOT_RETAIN_BYTES are discarded.",
            double(slots.global_free_dirty_bytes), node_label);
    process_metrics(m);
    return m.str();
}

void Node::report() {
    const std::uint64_t now = now_us();
    if (now - last_report_us_ < 5'000'000) return;
    const double secs = double(now - last_report_us_) / 1e6;
    std::uint64_t players = 0, cmds = 0, ds = 0, dbytes = 0, keys = 0, ns = 0, refused = 0;
    for (auto& s : shards_) {
        players += s->players.load();
        cmds += s->commands.get();
        ds += s->deltas.get();
        dbytes += s->delta_bytes.get();
        keys += s->key_deltas.get();
        ns += s->command_ns.get();
        refused += s->refused.get();
    }
    std::fprintf(stderr,
                 "node %u: players %llu | commands %.0f/s (%.2f us in shard) refused %llu | deltas %.0f/s, %.1f B avg, %llu key | "
                 "saves %llu (%.1f MB, %llu batches) | migrations out %llu in %llu | unknown %llu\n",
                 id(), ull(players), double(cmds - last_commands_) / secs,
                 cmds ? double(ns) / double(cmds) / 1000.0 : 0.0, ull(refused),
                 double(ds - last_deltas_) / secs, ds ? double(dbytes) / double(ds) : 0.0,
                 ull(keys), ull(writer_->writes.get()), double(writer_->bytes.get()) / 1e6,
                 ull(writer_->batches.get()), ull(migrations_out.get()), ull(migrations_in.get()),
                 ull(unknowns.get()));
    last_report_us_ = now;
    last_commands_ = cmds;
    last_deltas_ = ds;
}

// POST /migrate?to=NODE&player=ID: one player; &count=N: up to N players,
// taken shard by shard.
AdminResponse Node::admin_migrate(const AdminRequest& req) {
    auto num = [&](const char* k, std::uint64_t& out) {
        auto it = req.query.find(k);
        if (it == req.query.end() || it->second.empty()) return false;
        char* end = nullptr;
        out = std::strtoull(it->second.c_str(), &end, 10);
        return *end == '\0';
    };
    std::uint64_t to = 0, player = 0, count = 0;
    const bool one = num("player", player), many = num("count", count);
    if (!num("to", to) || one == many)
        return AdminResponse{400, "usage: POST /migrate?to=NODE&player=ID or ?to=NODE&count=N\n"};
    if (to >= nodes() || to == id()) return AdminResponse{400, "no such other node\n"};
    if (!peer_up(std::uint32_t(to))) return AdminResponse{503, "no verified link to that node\n"};
    if (one) {
        shard_of(player).post([player, to](Shard& s) { s.migrate_out(player, std::uint32_t(to), kAnyGateway); });
        return AdminResponse{202, "migration requested\n"};
    }
    std::size_t started = 0;
    for (auto& s : shards_) {
        if (started >= count) break;
        auto done = std::make_shared<std::promise<std::size_t>>();
        auto answer = done->get_future();
        const std::size_t left = count - started;
        s->post([done, to, left](Shard& sh) { done->set_value(sh.migrate_some(std::uint32_t(to), left)); });
        if (answer.wait_for(std::chrono::seconds(2)) != std::future_status::ready)
            return AdminResponse{503, "a shard did not answer\n"};
        started += answer.get();
    }
    return AdminResponse{200, std::to_string(started) + " migrations started\n"};
}

// POST /reload-config: the table is read and checked here, then each shard
// takes it in turn, between its jobs.
AdminResponse Node::admin_reload_config() {
    if (opt_.config_file.empty()) return AdminResponse{409, "the node was started without --config-file\n"};
    std::lock_guard<std::mutex> lock(reload_mutex_);
    std::string wire, error;
    if (!read_file(opt_.config_file, wire, error)) return AdminResponse{500, error + "\n"};
    XReceiver<XLink::server_peer> rx{grow_to(kConfigLimit)};
    auto table = rx.load<game::ConfigTable>(wire);
    if (!table) return AdminResponse{400, "the receiver refused the table\n"};
    const std::uint32_t version = table->read([](const game::ConfigTable& c) { return c.version; });
    for (std::size_t i = 0; i < shards_.size(); ++i) {
        auto done = std::make_shared<std::promise<bool>>();
        auto answer = done->get_future();
        shards_[i]->post([done, wire](Shard& sh) { done->set_value(sh.reload_config(wire)); });
        if (answer.wait_for(std::chrono::seconds(2)) != std::future_status::ready || !answer.get())
            return AdminResponse{500, "shard " + std::to_string(i) + " did not take the table\n"};
    }
    config_reloads.add();
    std::fprintf(stderr, "node %u: configuration table version %u on %zu shards\n", id(), version, shards_.size());
    return AdminResponse{200, "version " + std::to_string(version) + " on " + std::to_string(shards_.size()) + " shards\n"};
}

int Node::run() {
    if (opt_.node >= opt_.nodes.size()) {
        std::fprintf(stderr, "gs_logic: --node must index --nodes\n");
        return 2;
    }
    std::string host;
    std::uint16_t port = 0;
    if (!parse_host_port(opt_.nodes[opt_.node], host, port)) return 2;
    const int lfd = listen_tcp(port, opt_.bind_address);
    if (lfd < 0) {
        std::fprintf(stderr, "gs_logic: cannot listen on %s:%u\n", opt_.bind_address.c_str(), port);
        return 1;
    }
    // Storage first: the saves a shutdown could not write, then a new
    // incarnation. Redis gets 10 s to answer.
    if (opt_.spill_file.empty()) opt_.spill_file = "gs_logic." + std::to_string(opt_.node) + ".spill";
    StartupReport started;
    std::string error;
    if (!store_startup(opt_.redis, id(), opt_.spill_file, now_us() + 10'000'000, started, error)) {
        std::fprintf(stderr, "gs_logic: %s\n", error.c_str());
        return 1;
    }
    incarnation_ = started.incarnation;
    if (started.replayed || started.replay_refused)
        std::fprintf(stderr, "node %u: wrote %zu saves from %s (%zu refused: another owner has them now)\n", id(),
                     started.replayed, opt_.spill_file.c_str(), started.replay_refused);
    writer_ = std::make_unique<Writer>(
        opt_.redis, id(), incarnation_, opt_.flush_ms,
        Writer::Hooks{[this](EntityKind kind, std::uint64_t eid, const std::string& token) {
            shard_of(eid).post([kind, eid, token](Shard& s) { s.fenced(kind, eid, token); });
        }});
    loader_ = std::make_unique<Loader>(opt_.redis, id(), incarnation_);
    peer_out_.assign(nodes(), 0);
    peer_verified_.assign(nodes(), false);
    peer_backoff_.assign(nodes(), Backoff{});
    peer_started_us_.assign(nodes(), 0);
    for (std::uint32_t j = 0; j < nodes(); ++j) peer_up_.push_back(std::make_unique<Gauge>());
    std::string config = build_config();
    if (!opt_.config_file.empty() && !read_file(opt_.config_file, config, error)) {
        std::fprintf(stderr, "gs_logic: %s\n", error.c_str());
        return 1;
    }
    for (std::uint32_t i = 0; i < opt_.shards; ++i) shards_.push_back(std::make_unique<Shard>(*this, i));
    writer_->start();
    loader_->start();
    for (auto& s : shards_)
        if (!s->start(config)) {
            std::fprintf(stderr, "gs_logic: the configuration table was refused by the receiver\n");
            return 1;
        }
    if (opt_.admin_port) {
        admin_.route("GET", "/metrics", [this](const AdminRequest&) {
            return AdminResponse{200, metrics(), "text/plain; version=0.0.4; charset=utf-8"};
        });
        // 503 while degraded: Redis has not taken the saves for over 5 x --flush-ms.
        admin_.route("GET", "/healthz", [this](const AdminRequest&) {
            const std::uint64_t now = now_us();
            if (!writer_->degraded(now)) return AdminResponse{200, "ok\n"};
            return AdminResponse{503, "degraded: " + std::to_string(writer_->backlog_entities.get()) +
                                          " saves not confirmed by Redis, the oldest for " +
                                          std::to_string(writer_->oldest_age_us(now) / 1000) + " ms\n"};
        });
        admin_.route("POST", "/migrate", [this](const AdminRequest& req) { return admin_migrate(req); });
        admin_.route("POST", "/drain", [this](const AdminRequest&) {
            if (!draining_.exchange(true))
                std::fprintf(stderr, "node %u: draining (%llu players)\n", id(), ull(players_total.load()));
            for (auto& s : shards_) s->post([](Shard& sh) { sh.pump_moves(); });
            return AdminResponse{202, "draining: " + std::to_string(players_total.load()) + " players to move\n"};
        });
        admin_.route("POST", "/rebalance", [this](const AdminRequest&) {
            const std::uint64_t epoch = rebalance_epoch_.fetch_add(1) + 1;
            std::fprintf(stderr, "node %u: rebalance %llu\n", id(), ull(epoch));
            for (auto& s : shards_) s->post([](Shard& sh) { sh.pump_moves(); });
            return AdminResponse{202, "rebalance requested\n"};
        });
        admin_.route("POST", "/reload-config", [this](const AdminRequest&) { return admin_reload_config(); });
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
    std::fprintf(stderr,
                 "node %u: listening on %u, %u shards, redis %s, incarnation %llu, protocol %u, release %s, "
                 "baseline %s, delta digest %s\n",
                 id(), port, opt_.shards, opt_.redis.c_str(), ull(incarnation_), kProtocolVersion, kRelease,
                 opt_.baseline == XDeltaRecord::touches ? "touches" : "copy", opt_.delta_digest ? "on" : "off");
    last_report_us_ = now_us();
    loop_.run(200, [this] {
        if (g_stop || writer_->superseded()) loop_.stop();
        connect_peers();
        publish();
        report();
    });
    return shutdown();
}

// Every entity is saved and released; the writer gets --shutdown-timeout-ms
// to write them. What it could not write goes to the spill file (status 4),
// written at the next start. A superseded node exits with 3.
int Node::shutdown() {
    admin_.stop();
    loader_->stop();
    for (auto& s : shards_) s->stop();
    std::vector<SaveItem> left = writer_->finish(now_us() + std::uint64_t(opt_.shutdown_timeout_ms) * 1000);
    const bool superseded = writer_->superseded();
    std::fprintf(stderr, "node %u: stopped; %llu saves written, %llu refused by the owner check\n", id(),
                 ull(writer_->writes.get()), ull(writer_->refused.get()));
    int status = superseded ? 3 : 0;
    if (!left.empty()) {
        std::string error;
        if (!write_spill_file(opt_.spill_file, left, error)) {
            std::fprintf(stderr, "node %u: %zu saves not written to Redis, and the spill file failed: %s\n", id(),
                         left.size(), error.c_str());
            return 5;
        }
        std::fprintf(stderr,
                     "node %u: %zu saves not written to Redis within %d ms: kept in %s, written at the next start\n",
                     id(), left.size(), opt_.shutdown_timeout_ms, opt_.spill_file.c_str());
        if (!superseded) status = 4;
    }
    if (superseded)
        std::fprintf(stderr, "node %u: exiting: superseded by a newer incarnation of node %u\n", id(), id());
    return status;
}

bool read_file(const std::string& path, std::string& out, std::string& error) {
    FILE* f = std::fopen(path.c_str(), "rb");
    if (!f) {
        error = "cannot open " + path + ": " + std::strerror(errno);
        return false;
    }
    out.clear();
    char buf[65536];
    std::size_t n;
    while ((n = std::fread(buf, 1, sizeof buf, f)) > 0) out.append(buf, n);
    const bool ok = !std::ferror(f);
    std::fclose(f);
    if (!ok) error = "cannot read " + path;
    return ok;
}

// gs_logic --write-config: the table as the offline tool would write it.
int write_config(const std::string& path, std::int64_t farm_gold_per_level, std::uint32_t version) {
    const std::string tmp = path + ".tmp";
    const std::string bytes = build_config(farm_gold_per_level, version);
    FILE* f = std::fopen(tmp.c_str(), "wb");
    if (!f || std::fwrite(bytes.data(), 1, bytes.size(), f) != bytes.size() || std::fclose(f) != 0 ||
        std::rename(tmp.c_str(), path.c_str()) != 0) {
        std::fprintf(stderr, "gs_logic: cannot write %s\n", path.c_str());
        return 1;
    }
    std::printf("configuration table version %u (farm %lld gold per level) written to %s\n", version,
                static_cast<long long>(farm_gold_per_level), path.c_str());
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
    "usage: gs_logic --node I --nodes h:p,h:p [--shards N] [--bind IPv4] [--redis h:p] [--flush-ms MS]\n"
    "                [--admin-port P]\n"
    "                [--new-player-profile minimal|slg] [--detach-grace-ms MS] [--max-players N]\n"
    "                [--join-timeout-ms MS] [--shutdown-timeout-ms MS] [--spill-file PATH]\n"
    "                [--config-file PATH] [--baseline copy|touches] [--delta-digest on|off]\n"
    "       gs_logic --write-config PATH [--farm-gold-per-level N] [--config-version V]\n";
}  // namespace

int main(int argc, char** argv) {
    gs::Options o;
    std::string write_config;
    std::int64_t farm_gold = gs::kFarmGoldPerLevel;
    std::uint32_t config_version = 1;
    for (int i = 1; i + 1 < argc; i += 2) {
        const std::string k = argv[i], v = argv[i + 1];
        if (k == "--write-config") write_config = v;
        else if (k == "--farm-gold-per-level") farm_gold = std::strtoll(v.c_str(), nullptr, 10);
        else if (k == "--config-version") config_version = std::uint32_t(std::strtoul(v.c_str(), nullptr, 10));
        else if (k == "--config-file") o.config_file = v;
        else if (k == "--node") o.node = std::uint32_t(std::strtoul(v.c_str(), nullptr, 10));
        else if (k == "--nodes") o.nodes = gs::split(v);
        else if (k == "--shards") o.shards = std::uint32_t(std::strtoul(v.c_str(), nullptr, 10));
        else if (k == "--bind") o.bind_address = v;
        else if (k == "--redis") o.redis = v;
        else if (k == "--flush-ms") o.flush_ms = std::atoi(v.c_str());
        else if (k == "--admin-port") o.admin_port = std::uint16_t(std::strtoul(v.c_str(), nullptr, 10));
        else if (k == "--detach-grace-ms") o.detach_grace_ms = std::atoi(v.c_str());
        else if (k == "--max-players") o.max_players = std::strtoull(v.c_str(), nullptr, 10);
        else if (k == "--baseline" && (v == "copy" || v == "touches"))
            o.baseline = v == "copy" ? gs::XDeltaRecord::copy : gs::XDeltaRecord::touches;
        else if (k == "--delta-digest" && (v == "on" || v == "off")) o.delta_digest = v == "on";
        else if (k == "--join-timeout-ms") o.join_timeout_ms = std::atoi(v.c_str());
        else if (k == "--shutdown-timeout-ms") o.shutdown_timeout_ms = std::atoi(v.c_str());
        else if (k == "--spill-file") o.spill_file = v;
        else if (k == "--new-player-profile" && gs::parse_profile(v, o.profile)) {
        } else {
            std::fprintf(stderr, "%s", kUsage);
            return 2;
        }
    }
    if (!write_config.empty()) return gs::write_config(write_config, farm_gold, config_version);
    if (o.nodes.empty() || o.shards == 0) {
        std::fprintf(stderr, "%s", kUsage);
        return 2;
    }
    std::signal(SIGINT, gs::on_signal);
    std::signal(SIGTERM, gs::on_signal);
    gs::Node node(o);
    return node.run();
}
