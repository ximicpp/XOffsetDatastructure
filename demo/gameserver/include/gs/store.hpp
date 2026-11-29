// Game server demo: storage and ownership in Redis (README "Storage and
// ownership").
//
// Redis decides who owns an entity (a player with its city, an alliance):
//   gs:incarnation          INCR'd by every logic node when it starts
//   gs:node:<i>             node i's current incarnation
//   gs:owner:<kind>:<id>    the owner token "<node>:<incarnation>:<claim>"
//                           (kind: player or alliance; claim: a number the
//                           node never uses twice in one incarnation)
//   gs:ver:<kind>:<id>      the version of the save Redis holds, per owner
//   gs:player:<id>, gs:city:<id>, gs:alliance:<id>  the saves (game.hpp)
//
// Every access is one Lua script, so the owner check and the write are one
// step:
//   claim         takes the entity when nobody owns it, this incarnation of
//                 the node owns it, or its owner's incarnation is no longer
//                 that node's current one; returns the saves (a load and a
//                 claim are one round trip), else the owner
//   save          writes the saves (a player and its city together) when the
//                 token is the owner and the version is newer than Redis's
//   save_release  the same, then drops the owner record (logout, unload,
//                 shutdown)
//   transfer      moves the owner record from one token to another while
//                 it is still the first: the target of a migration takes
//                 it from the source's token, and a source that got no
//                 answer moves it to a new token of its own (migrate.hpp),
//                 so exactly one of the two succeeds
// A save from a token that is not the owner writes nothing: the node gives
// the entity up. A save older than the one Redis holds (a pipeline sent
// before a timeout and run after the next one) writes nothing either.
//
// Threads: one Writer (write-behind saves) and a Loader with two threads
// (claims and transfers), each with its own connection, so a shard thread
// never waits for Redis.
#ifndef GS_STORE_HPP
#define GS_STORE_HPP

#include "gs/metrics.hpp"
#include "gs/net.hpp"
#include "gs/redis.hpp"

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <functional>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_map>
#include <vector>

namespace gs {

enum class EntityKind : std::uint8_t { player = 0, alliance = 1 };

struct OwnerToken {
    std::uint32_t node = 0;
    std::uint64_t incarnation = 0;
    std::uint64_t claim = 0;
    std::string str() const;
    static std::optional<OwnerToken> parse(std::string_view s);
};

std::string owner_key(EntityKind kind, std::uint64_t id);
std::string version_key(EntityKind kind, std::uint64_t id);
std::string node_key(std::uint32_t node);
// The keys of the entity's saves: the player's and its city's, or the
// alliance's.
std::vector<std::string> data_keys(EntityKind kind, std::uint64_t id);

// The Lua scripts (store.cpp).
enum Script : std::uint8_t { script_claim, script_save, script_save_release, script_transfer, kScripts };

// One save handed to the Writer.
struct SaveItem {
    EntityKind kind = EntityKind::player;
    bool release = false;  // save_release
    std::uint64_t id = 0;
    std::string token;
    std::uint64_t version = 0;        // grows with every save the node hands over
    std::vector<std::string> images;  // one per data key; empty: release only
    std::uint64_t since_us = 0;       // when the oldest change it holds was handed over
    std::size_t bytes() const {
        std::size_t n = 0;
        for (const auto& s : images) n += s.size();
        return n;
    }
};

// The spill file: saves not written at shutdown, written again at the next
// start (only while their token still owns the entity).
std::string encode_spill(const std::vector<SaveItem>& items);
bool decode_spill(std::string_view bytes, std::vector<SaveItem>& out);
bool write_spill_file(const std::string& path, const std::vector<SaveItem>& items, std::string& error);

// A connection that loads the scripts after every connect and backs off
// (100 ms to 2 s) after a failure.
class StoreConn {
public:
    explicit StoreConn(std::string addr) : addr_(std::move(addr)) {}
    // Connected with the scripts loaded; false (at once) while backing off.
    bool ready();
    // The connection failed or answered NOSCRIPT: closed, backing off.
    void failed();
    Redis& redis() { return redis_; }
    const std::string& sha(Script s) const { return sha_[s]; }
    Counter* reconnects = nullptr;  // connects after the first

private:
    std::string addr_;
    Redis redis_;
    Backoff backoff_;
    std::string sha_[kScripts];
    bool ever_ = false;
};

// One script reply, parsed.
struct ScriptReply {
    enum Status : std::uint8_t { ok, refused, stale, failed } status = failed;
    std::string owner;  // refused: the current owner ("" when nobody)
    std::string live;   // refused save: the writer's node's current incarnation in Redis
    std::vector<std::optional<std::string>> images;  // claim: the saves (nullopt: none)
};
ScriptReply parse_claim(const RespValue& v);
ScriptReply parse_save(const RespValue& v);
ScriptReply parse_transfer(const RespValue& v);

// Startup, before anything is served: connects (retrying until the
// deadline), writes the spill file's saves (then deletes it), takes a new
// incarnation and sets gs:node:<node>. False with a message on failure.
struct StartupReport {
    std::uint64_t incarnation = 0;
    std::size_t replayed = 0, replay_refused = 0;
};
bool store_startup(const std::string& addr, std::uint32_t node, const std::string& spill_file,
                   std::uint64_t deadline_us, StartupReport& out, std::string& error);

// ---- Writer: the write-behind thread ------------------------------------------------

// Shards hand saves here and go on. The newest save of each entity replaces
// an older one not yet written, so the backlog holds at most one save per
// entity. A failed round goes back into the backlog and the thread retries
// with a backoff; when the oldest change waits longer than 5 x flush_ms the
// node is degraded (new logins get storage_unavailable).
class Writer {
public:
    struct Hooks {
        // A save the owner check refused, for a token that is not the
        // owner: the shard gives the entity up if it still holds it with
        // that token. Runs on the writer thread.
        std::function<void(EntityKind, std::uint64_t id, const std::string& token)> fenced;
    };
    Writer(std::string addr, std::uint32_t node, std::uint64_t incarnation, int flush_ms, Hooks hooks);
    ~Writer();

    void start();
    void put(SaveItem item);
    // A save of the entity Redis has not confirmed (waiting or being
    // written). A claim waits until there is none, so it reads the newest.
    bool unconfirmed(EntityKind kind, std::uint64_t id) const;
    bool degraded(std::uint64_t now) const;
    std::uint64_t oldest_age_us(std::uint64_t now) const;
    // Redis says another incarnation of this node started: it stops serving.
    bool superseded() const { return superseded_.load(); }
    // Shutdown: writes until the backlog is empty or the deadline passes,
    // stops the thread and returns what is left.
    std::vector<SaveItem> finish(std::uint64_t deadline_us);

    Counter writes, bytes, batches, failures, refused, stale, reconnects;
    Gauge backlog_entities, backlog_bytes;

private:
    using Map = std::unordered_map<std::uint64_t, SaveItem>;  // (id, kind) -> its newest save
    static std::uint64_t slot(EntityKind kind, std::uint64_t id) { return id * 2 + std::uint64_t(kind); }
    void run();
    void merge_back(std::vector<SaveItem>& items);  // lock held
    void update_gauges();                           // lock held
    void mark_superseded(const std::string& live);

    std::string addr_;
    std::uint32_t node_;
    std::uint64_t incarnation_;
    std::uint64_t degrade_us_;
    Hooks hooks_;
    std::thread worker_;
    mutable std::mutex mutex_;
    std::condition_variable wake_;
    Map pending_;
    std::vector<SaveItem> inflight_;  // the round being written (lock held to change it)
    std::size_t pending_bytes_ = 0, inflight_bytes_ = 0;
    std::atomic<std::uint64_t> oldest_us_{0};  // 0: nothing waits
    std::atomic<bool> superseded_{false};
    bool stopping_ = false;
    std::uint64_t deadline_us_ = 0;
};

// ---- Loader: claims and transfers off the shard threads -----------------------------

struct LoadResult {
    enum Status : std::uint8_t {
        claimed,  // the entity is the requester's now; images hold the saves
        held,     // another live incarnation owns it: holder is its node
        failed,   // Redis did not answer (or answered an error)
    } status = failed;
    std::uint32_t holder = 0;
    std::string prev_owner;                          // claimed: the owner before ("" when nobody)
    std::vector<std::optional<std::string>> images;  // claimed: one per data key
};

class Loader {
public:
    struct Request {
        enum Op : std::uint8_t { claim, transfer } op = claim;
        EntityKind kind = EntityKind::player;
        std::uint64_t id = 0;
        std::string token;       // claim: the new owner; transfer: the target
        std::string from_token;  // transfer: the source
        std::function<void(LoadResult)> done;  // runs on a loader thread
    };
    Loader(std::string addr, std::uint32_t node, std::uint64_t incarnation, int threads = 2, std::size_t batch = 64);
    ~Loader();
    void start();
    void stop();  // the requests still queued fail
    void submit(Request r);

    Counter round_trips, claims, transfers, failures, reconnects;
    Gauge queued;

private:
    void run();

    std::string addr_;
    std::string node_str_, incarnation_str_;
    int threads_;
    std::size_t batch_;
    std::vector<std::thread> workers_;
    std::mutex mutex_;
    std::condition_variable wake_;
    std::deque<Request> queue_;
    bool stopping_ = false;
};

}  // namespace gs

#endif
