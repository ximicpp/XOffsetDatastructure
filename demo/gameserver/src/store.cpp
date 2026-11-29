// Game server demo: storage and ownership in Redis (see store.hpp).
#include "gs/store.hpp"

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <unistd.h>

namespace gs {
namespace {

unsigned long long ull(std::uint64_t v) { return static_cast<unsigned long long>(v); }

const char* kind_name(EntityKind k) { return k == EntityKind::player ? "player" : "alliance"; }

// KEYS: owner, version, saves...   ARGV: token, node, incarnation
// The owner's incarnation is live when it is still gs:node:<its node>.
constexpr const char* kClaim = R"lua(
local cur = redis.call('GET', KEYS[1])
if cur and cur ~= ARGV[1] then
  local n, inc = string.match(cur, '^(%d+):(%d+):')
  if n and (n ~= ARGV[2] or inc ~= ARGV[3]) and redis.call('GET', 'gs:node:' .. n) == inc then
    return {0, cur}
  end
end
if cur ~= ARGV[1] then
  redis.call('SET', KEYS[1], ARGV[1])
  redis.call('DEL', KEYS[2])
end
local out = {1, cur or ''}
for i = 3, #KEYS do out[#out + 1] = redis.call('GET', KEYS[i]) end
return out
)lua";

// KEYS: owner, version, saves...   ARGV: token, version, node, images...
constexpr const char* kSave = R"lua(
local cur = redis.call('GET', KEYS[1])
if cur ~= ARGV[1] then
  return {0, cur or '', redis.call('GET', 'gs:node:' .. ARGV[3]) or ''}
end
if tonumber(ARGV[2]) <= tonumber(redis.call('GET', KEYS[2]) or '0') then return {2} end
redis.call('SET', KEYS[2], ARGV[2])
for i = 3, #KEYS do redis.call('SET', KEYS[i], ARGV[i + 1]) end
return {1}
)lua";

// The same, then the owner record goes.
constexpr const char* kSaveRelease = R"lua(
local cur = redis.call('GET', KEYS[1])
if cur ~= ARGV[1] then
  return {0, cur or '', redis.call('GET', 'gs:node:' .. ARGV[3]) or ''}
end
if tonumber(ARGV[2]) <= tonumber(redis.call('GET', KEYS[2]) or '0') then return {2} end
for i = 3, #KEYS do redis.call('SET', KEYS[i], ARGV[i + 1]) end
redis.call('DEL', KEYS[1], KEYS[2])
return {1}
)lua";

// KEYS: owner, version   ARGV: from, to
constexpr const char* kTransfer = R"lua(
local cur = redis.call('GET', KEYS[1])
if cur == ARGV[2] then return {1} end
if cur ~= ARGV[1] then return {0, cur or ''} end
redis.call('SET', KEYS[1], ARGV[2])
redis.call('DEL', KEYS[2])
return {1}
)lua";

constexpr const char* kScriptText[kScripts] = {kClaim, kSave, kSaveRelease, kTransfer};

// A save (or release) on the pipeline: EVALSHA sha n owner version saves... token version node images...
void queue_save(StoreConn& conn, const SaveItem& item, const std::string& node) {
    const std::string owner = owner_key(item.kind, item.id), ver = version_key(item.kind, item.id);
    const std::vector<std::string> data = data_keys(item.kind, item.id);
    const std::size_t nimg = std::min(item.images.size(), data.size());
    const std::string nkeys = std::to_string(2 + nimg), version = std::to_string(item.version);
    std::vector<std::string_view> args{"EVALSHA", conn.sha(item.release ? script_save_release : script_save), nkeys,
                                       owner, ver};
    for (std::size_t i = 0; i < nimg; ++i) args.push_back(data[i]);
    args.push_back(item.token);
    args.push_back(version);
    args.push_back(node);
    for (std::size_t i = 0; i < nimg; ++i) args.push_back(item.images[i]);
    conn.redis().queue(args);
}

bool is_noscript(const RespValue& v) { return v.type == RespValue::error && v.str.rfind("NOSCRIPT", 0) == 0; }

bool read_file(const std::string& path, std::string& out) {
    FILE* f = std::fopen(path.c_str(), "rb");
    if (!f) return false;
    char buf[1 << 16];
    std::size_t n;
    while ((n = std::fread(buf, 1, sizeof buf, f)) > 0) out.append(buf, n);
    std::fclose(f);
    return true;
}

std::string_view take(Reader& r, std::size_t n) {
    if (r.s.size() - r.pos < n) {
        r.ok = false;
        r.pos = r.s.size();
        return {};
    }
    std::string_view v = r.s.substr(r.pos, n);
    r.pos += n;
    return v;
}

constexpr std::string_view kSpillMagic = "GSSPILL1";

}  // namespace

// ---- Tokens and keys ------------------------------------------------------------

std::string OwnerToken::str() const {
    return std::to_string(node) + ":" + std::to_string(incarnation) + ":" + std::to_string(claim);
}

std::optional<OwnerToken> OwnerToken::parse(std::string_view s) {
    std::uint64_t v[3] = {};
    std::size_t field = 0, digits = 0;
    for (char ch : s) {
        if (ch == ':') {
            if (digits == 0 || ++field > 2) return std::nullopt;
            digits = 0;
            continue;
        }
        if (ch < '0' || ch > '9' || digits >= 19) return std::nullopt;
        v[field] = v[field] * 10 + std::uint64_t(ch - '0');
        ++digits;
    }
    if (field != 2 || digits == 0 || v[0] > 0xFFFFFFFFu) return std::nullopt;
    return OwnerToken{std::uint32_t(v[0]), v[1], v[2]};
}

std::string owner_key(EntityKind kind, std::uint64_t id) {
    return std::string("gs:owner:") + kind_name(kind) + ":" + std::to_string(id);
}
std::string version_key(EntityKind kind, std::uint64_t id) {
    return std::string("gs:ver:") + kind_name(kind) + ":" + std::to_string(id);
}
std::string node_key(std::uint32_t node) { return "gs:node:" + std::to_string(node); }

std::vector<std::string> data_keys(EntityKind kind, std::uint64_t id) {
    if (kind == EntityKind::alliance) return {"gs:alliance:" + std::to_string(id)};
    return {"gs:player:" + std::to_string(id), "gs:city:" + std::to_string(id)};
}

// ---- The spill file ------------------------------------------------------------
//
// "GSSPILL1", u32 count, u32 0, then per save: u8 kind, u8 release, u16
// images, u32 token size, u64 id, u64 version, token, then per image u32
// size and its bytes. Little-endian.

std::string encode_spill(const std::vector<SaveItem>& items) {
    std::string out(kSpillMagic);
    put_u32(out, std::uint32_t(items.size()));
    put_u32(out, 0);
    for (const SaveItem& it : items) {
        put_u8(out, std::uint8_t(it.kind));
        put_u8(out, it.release ? 1 : 0);
        out.push_back(char(it.images.size() & 0xFF));
        out.push_back(char((it.images.size() >> 8) & 0xFF));
        put_u32(out, std::uint32_t(it.token.size()));
        put_u64(out, it.id);
        put_u64(out, it.version);
        out += it.token;
        for (const std::string& img : it.images) {
            put_u32(out, std::uint32_t(img.size()));
            out += img;
        }
    }
    return out;
}

bool decode_spill(std::string_view bytes, std::vector<SaveItem>& out) {
    out.clear();
    Reader r{bytes};
    if (take(r, kSpillMagic.size()) != kSpillMagic) return false;
    const std::uint32_t n = r.u32();
    (void)r.u32();
    for (std::uint32_t i = 0; i < n && r.ok; ++i) {
        SaveItem it;
        const std::uint8_t kind = r.u8();
        it.release = r.u8() != 0;
        const std::uint16_t images = r.u16();
        const std::uint32_t token = r.u32();
        it.id = r.u64();
        it.version = r.u64();
        it.token = std::string(take(r, token));
        if (kind > std::uint8_t(EntityKind::alliance) || images > 2) return false;
        it.kind = EntityKind(kind);
        for (std::uint16_t j = 0; j < images && r.ok; ++j) it.images.emplace_back(take(r, r.u32()));
        if (r.ok) out.push_back(std::move(it));
    }
    return r.ok && r.pos == bytes.size();
}

bool write_spill_file(const std::string& path, const std::vector<SaveItem>& items, std::string& error) {
    const std::string tmp = path + ".tmp", bytes = encode_spill(items);
    const int fd = ::open(tmp.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0600);
    if (fd < 0) {
        error = "cannot create " + tmp + ": " + std::strerror(errno);
        return false;
    }
    std::size_t pos = 0;
    while (pos < bytes.size()) {
        const ssize_t n = ::write(fd, bytes.data() + pos, bytes.size() - pos);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) {
            error = "cannot write " + tmp + ": " + std::strerror(errno);
            ::close(fd);
            return false;
        }
        pos += std::size_t(n);
    }
    const bool synced = ::fsync(fd) == 0;
    ::close(fd);
    if (!synced || std::rename(tmp.c_str(), path.c_str()) != 0) {
        error = "cannot write " + path + ": " + std::strerror(errno);
        return false;
    }
    return true;
}

// ---- Connections and replies ------------------------------------------------------

bool StoreConn::ready() {
    if (redis_.connected()) return true;
    const std::uint64_t now = now_us();
    if (!backoff_.due(now)) return false;
    backoff_.attempt(now);
    std::string host;
    std::uint16_t port = 0;
    if (!parse_host_port(addr_, host, port) || !redis_.connect(host, port)) return false;
    for (int s = 0; s < kScripts; ++s) {
        auto sha = redis_.script_load(kScriptText[s]);
        if (!sha) {
            redis_.close();
            return false;
        }
        sha_[s] = std::move(*sha);
    }
    if (ever_ && reconnects) reconnects->add();
    ever_ = true;
    backoff_.reset();
    return true;
}

void StoreConn::failed() {
    redis_.close();
    const std::uint64_t now = now_us();
    if (backoff_.due(now)) backoff_.attempt(now);
}

namespace {
bool is_int(const RespValue& v, std::int64_t n) { return v.type == RespValue::integer && v.number == n; }
std::string str_of(const RespValue& v) { return v.type == RespValue::bulk || v.type == RespValue::simple ? v.str : ""; }
}  // namespace

ScriptReply parse_claim(const RespValue& v) {
    ScriptReply r;
    if (v.type != RespValue::array || v.elements.size() < 2) return r;
    const auto& e = v.elements;
    if (is_int(e[0], 0)) {
        r.status = ScriptReply::refused;
        r.owner = str_of(e[1]);
        return r;
    }
    if (!is_int(e[0], 1)) return r;
    r.status = ScriptReply::ok;
    r.owner = str_of(e[1]);
    for (std::size_t i = 2; i < e.size(); ++i) {
        if (e[i].type == RespValue::bulk) r.images.emplace_back(e[i].str);
        else r.images.emplace_back(std::nullopt);
    }
    return r;
}

ScriptReply parse_save(const RespValue& v) {
    ScriptReply r;
    if (v.type != RespValue::array || v.elements.empty()) return r;
    const auto& e = v.elements;
    if (is_int(e[0], 1)) r.status = ScriptReply::ok;
    else if (is_int(e[0], 2)) r.status = ScriptReply::stale;
    else if (is_int(e[0], 0) && e.size() >= 3) {
        r.status = ScriptReply::refused;
        r.owner = str_of(e[1]);
        r.live = str_of(e[2]);
    }
    return r;
}

ScriptReply parse_transfer(const RespValue& v) {
    ScriptReply r;
    if (v.type != RespValue::array || v.elements.empty()) return r;
    const auto& e = v.elements;
    if (is_int(e[0], 1)) r.status = ScriptReply::ok;
    else if (is_int(e[0], 0) && e.size() >= 2) {
        r.status = ScriptReply::refused;
        r.owner = str_of(e[1]);
    }
    return r;
}

// ---- Startup ----------------------------------------------------------------------

bool store_startup(const std::string& addr, std::uint32_t node, const std::string& spill_file,
                   std::uint64_t deadline_us, StartupReport& out, std::string& error) {
    StoreConn conn(addr);
    while (!conn.ready()) {
        if (now_us() >= deadline_us) {
            error = "cannot reach redis " + addr + (conn.redis().error().empty() ? "" : ": " + conn.redis().error());
            return false;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
    }
    Redis& r = conn.redis();
    std::vector<RespValue> replies;
    std::string bytes;
    if (!spill_file.empty() && read_file(spill_file, bytes)) {
        std::vector<SaveItem> items;
        if (!decode_spill(bytes, items)) {
            error = "spill file " + spill_file + " is not readable (kept)";
            return false;
        }
        // Written with the tokens of the incarnation that spilled them: the
        // owner check passes only while nobody took the entity since.
        const std::string node_str = std::to_string(node);
        for (const SaveItem& it : items) queue_save(conn, it, node_str);
        if (!r.exec(replies)) {
            error = "replay of " + spill_file + " failed (kept): " + r.error();
            return false;
        }
        for (const RespValue& v : replies) {
            if (is_noscript(v) || v.type == RespValue::error) {
                error = "replay of " + spill_file + " failed (kept): " + v.str;
                return false;
            }
            if (parse_save(v).status == ScriptReply::ok) ++out.replayed;
            else ++out.replay_refused;
        }
        if (std::remove(spill_file.c_str()) != 0) {
            error = "cannot remove " + spill_file + " after its replay";
            return false;
        }
    }
    r.queue({"INCR", "gs:incarnation"});
    if (!r.exec(replies) || replies[0].type != RespValue::integer || replies[0].number <= 0) {
        error = "INCR gs:incarnation failed: " + (r.ok() ? replies.empty() ? "" : replies[0].str : r.error());
        return false;
    }
    out.incarnation = std::uint64_t(replies[0].number);
    const std::string inc = std::to_string(out.incarnation);
    if (!r.set(node_key(node), inc)) {
        error = "SET " + node_key(node) + " failed: " + r.error();
        return false;
    }
    return true;
}

// ---- Writer ----------------------------------------------------------------------

namespace {
constexpr std::size_t kRound = 1000;  // saves per pipeline
}  // namespace

Writer::Writer(std::string addr, std::uint32_t node, std::uint64_t incarnation, int flush_ms, Hooks hooks)
    : addr_(std::move(addr)),
      node_(node),
      incarnation_(incarnation),
      degrade_us_(std::uint64_t(std::max(flush_ms, 1)) * 5000),
      hooks_(std::move(hooks)) {}

Writer::~Writer() {
    if (worker_.joinable()) (void)finish(0);
}

void Writer::start() { worker_ = std::thread([this] { run(); }); }

void Writer::put(SaveItem item) {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        auto [it, fresh] = pending_.try_emplace(slot(item.kind, item.id));
        if (!fresh) {  // the newest save replaces the older one; its age is the older one's
            item.since_us = std::min(item.since_us, it->second.since_us);
            pending_bytes_ -= it->second.bytes();
        }
        pending_bytes_ += item.bytes();
        it->second = std::move(item);
        if (oldest_us_.load(std::memory_order_relaxed) == 0) oldest_us_.store(it->second.since_us);
        update_gauges();
    }
    wake_.notify_one();
}

bool Writer::unconfirmed(EntityKind kind, std::uint64_t id) const {
    std::lock_guard<std::mutex> lock(mutex_);
    if (pending_.count(slot(kind, id))) return true;
    for (const SaveItem& s : inflight_)
        if (s.kind == kind && s.id == id) return true;
    return false;
}

bool Writer::degraded(std::uint64_t now) const { return oldest_age_us(now) > degrade_us_; }

std::uint64_t Writer::oldest_age_us(std::uint64_t now) const {
    const std::uint64_t o = oldest_us_.load(std::memory_order_relaxed);
    return o && now > o ? now - o : 0;
}

std::vector<SaveItem> Writer::finish(std::uint64_t deadline_us) {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        stopping_ = true;
        deadline_us_ = deadline_us;
    }
    wake_.notify_one();
    if (worker_.joinable()) worker_.join();
    std::lock_guard<std::mutex> lock(mutex_);
    std::vector<SaveItem> left;
    for (auto& [k, v] : pending_) left.push_back(std::move(v));
    pending_.clear();
    pending_bytes_ = 0;
    update_gauges();
    return left;
}

void Writer::update_gauges() {
    backlog_entities.set(std::int64_t(pending_.size() + inflight_.size()));
    backlog_bytes.set(std::int64_t(pending_bytes_ + inflight_bytes_));
}

// A failed round: what a newer save did not replace waits again.
void Writer::merge_back(std::vector<SaveItem>& items) {
    for (SaveItem& item : items) {
        auto [it, fresh] = pending_.try_emplace(slot(item.kind, item.id));
        if (fresh) {
            pending_bytes_ += item.bytes();
            it->second = std::move(item);
        } else {
            it->second.since_us = std::min(it->second.since_us, item.since_us);
        }
    }
}

void Writer::mark_superseded(const std::string& live) {
    if (superseded_.exchange(true)) return;
    std::fprintf(stderr,
                 "gs_logic: node %u superseded: incarnation %llu is no longer current (Redis has %s); it stops "
                 "serving\n",
                 node_, ull(incarnation_), live.c_str());
}

void Writer::run() {
    StoreConn conn(addr_);
    conn.reconnects = &reconnects;
    const std::string nk = node_key(node_), node_str = std::to_string(node_), inc = std::to_string(incarnation_);
    std::vector<RespValue> replies;
    std::vector<SaveItem> back;
    std::vector<std::size_t> again;  // the round's saves that wait again
    Backoff retry;                 // after a failed round
    std::uint64_t next_check = 0;  // gs:node:<i> is read at least once a second
    std::uint64_t last_log_us = 0;
    for (;;) {
        {
            std::unique_lock<std::mutex> lock(mutex_);
            for (;;) {
                const std::uint64_t now = now_us();
                if (stopping_ && (pending_.empty() || now >= deadline_us_)) return;
                if (!pending_.empty() && retry.due(now)) break;
                if (now >= next_check) break;
                std::uint64_t until = next_check;
                if (!pending_.empty()) until = std::min(until, retry.next_us);
                if (stopping_) until = std::min(until, deadline_us_);
                if (until > now) wake_.wait_for(lock, std::chrono::microseconds(until - now));
            }
            const std::uint64_t now = now_us();
            if (!retry.due(now)) {  // only the check is due
            } else {
                for (auto it = pending_.begin(); it != pending_.end() && inflight_.size() < kRound;) {
                    inflight_bytes_ += it->second.bytes();
                    pending_bytes_ -= it->second.bytes();
                    inflight_.push_back(std::move(it->second));
                    it = pending_.erase(it);
                }
            }
        }
        const std::uint64_t t0 = now_us();
        next_check = t0 + 1'000'000;
        bool ok = conn.ready();
        if (ok) {
            for (const SaveItem& item : inflight_) queue_save(conn, item, node_str);
            conn.redis().queue({"GET", nk});
            ok = conn.redis().exec(replies);
        }
        again.clear();
        std::string live_now;
        bool noscript = false;
        if (!ok) {
            if (!inflight_.empty()) {
                failures.add();
                if (t0 - last_log_us > 2'000'000) {
                    std::fprintf(stderr, "node %u: storage: %zu saves not written (%s); retrying\n", node_,
                                 inflight_.size(), conn.redis().error().c_str());
                    last_log_us = t0;
                }
            }
            conn.failed();
            retry.attempt(t0);
            for (std::size_t i = 0; i < inflight_.size(); ++i) again.push_back(i);
        } else {
            // Superseded first: the refusals below are then handled as a
            // node that stops, not as entities another node took.
            for (std::size_t i = 0; i < inflight_.size(); ++i) {
                const ScriptReply rep = parse_save(replies[i]);
                if (rep.status == ScriptReply::refused && !rep.live.empty() && rep.live != inc) live_now = rep.live;
            }
            if (replies.back().type == RespValue::bulk && replies.back().str != inc) live_now = replies.back().str;
            if (!live_now.empty()) mark_superseded(live_now);
            std::size_t done = 0;
            for (std::size_t i = 0; i < inflight_.size(); ++i) {
                SaveItem& item = inflight_[i];
                const ScriptReply rep = parse_save(replies[i]);
                switch (rep.status) {
                    case ScriptReply::ok:
                        writes.add();
                        bytes.add(item.bytes());
                        ++done;
                        break;
                    case ScriptReply::stale: stale.add(); break;  // Redis holds a newer save of this owner
                    case ScriptReply::refused:
                        refused.add();
                        if (hooks_.fenced) hooks_.fenced(item.kind, item.id, item.token);
                        break;
                    case ScriptReply::failed:
                        noscript = noscript || is_noscript(replies[i]);
                        again.push_back(i);
                        break;
                }
            }
            if (done) batches.add();
            if (again.empty()) {
                retry.reset();
            } else {
                failures.add();
                retry.attempt(t0);
                if (t0 - last_log_us > 2'000'000) {
                    std::fprintf(stderr, "node %u: storage: %zu saves answered with an error; retrying\n", node_,
                                 again.size());
                    last_log_us = t0;
                }
            }
            if (noscript) conn.failed();  // the scripts are loaded again on the next connect
        }
        // inflight_ changes only under the lock: the shards read it
        // (unconfirmed, the gauges).
        std::lock_guard<std::mutex> lock(mutex_);
        back.clear();
        for (std::size_t i : again) back.push_back(std::move(inflight_[i]));
        inflight_.clear();
        inflight_bytes_ = 0;
        merge_back(back);
        std::uint64_t oldest = 0;
        for (const auto& [k, v] : pending_)
            if (oldest == 0 || v.since_us < oldest) oldest = v.since_us;
        oldest_us_.store(oldest);
        update_gauges();
    }
}

// ---- Loader ----------------------------------------------------------------------

Loader::Loader(std::string addr, std::uint32_t node, std::uint64_t incarnation, int threads, std::size_t batch)
    : addr_(std::move(addr)),
      node_str_(std::to_string(node)),
      incarnation_str_(std::to_string(incarnation)),
      threads_(threads),
      batch_(batch) {}

Loader::~Loader() { stop(); }

void Loader::start() {
    for (int i = 0; i < threads_; ++i) workers_.emplace_back([this] { run(); });
}

void Loader::stop() {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        stopping_ = true;
    }
    wake_.notify_all();
    for (auto& t : workers_)
        if (t.joinable()) t.join();
    workers_.clear();
}

void Loader::submit(Request r) {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        queue_.push_back(std::move(r));
        queued.set(std::int64_t(queue_.size()));
    }
    wake_.notify_one();
}

void Loader::run() {
    StoreConn conn(addr_);
    conn.reconnects = &reconnects;
    std::vector<Request> batch;
    std::vector<RespValue> replies;
    for (;;) {
        batch.clear();
        {
            std::unique_lock<std::mutex> lock(mutex_);
            wake_.wait(lock, [&] { return stopping_ || !queue_.empty(); });
            if (stopping_) return;
            while (!queue_.empty() && batch.size() < batch_) {
                batch.push_back(std::move(queue_.front()));
                queue_.pop_front();
            }
            queued.set(std::int64_t(queue_.size()));
        }
        bool ok = conn.ready();
        if (ok) {
            for (const Request& q : batch) {
                const std::string owner = owner_key(q.kind, q.id), ver = version_key(q.kind, q.id);
                if (q.op == Request::claim) {
                    const std::vector<std::string> data = data_keys(q.kind, q.id);
                    const std::string nkeys = std::to_string(2 + data.size());
                    std::vector<std::string_view> args{"EVALSHA", conn.sha(script_claim), nkeys, owner, ver};
                    for (const auto& k : data) args.push_back(k);
                    args.push_back(q.token);
                    args.push_back(node_str_);
                    args.push_back(incarnation_str_);
                    conn.redis().queue(args);
                } else {
                    conn.redis().queue({"EVALSHA", conn.sha(script_transfer), "2", owner, ver, q.from_token, q.token});
                }
            }
            ok = conn.redis().exec(replies);
            round_trips.add();
        }
        if (!ok) {
            failures.add();
            conn.failed();
        }
        bool noscript = false;
        for (std::size_t i = 0; i < batch.size(); ++i) {
            Request& q = batch[i];
            LoadResult res;
            if (ok) {
                const ScriptReply rep = q.op == Request::claim ? parse_claim(replies[i]) : parse_transfer(replies[i]);
                noscript = noscript || is_noscript(replies[i]);
                if (rep.status == ScriptReply::ok) {
                    res.status = LoadResult::claimed;
                    res.prev_owner = rep.owner;
                    res.images = rep.images;
                } else if (rep.status == ScriptReply::refused) {
                    res.status = LoadResult::held;
                    if (auto t = OwnerToken::parse(rep.owner)) res.holder = t->node;
                    res.prev_owner = rep.owner;
                }
            }
            (q.op == Request::claim ? claims : transfers).add();
            q.done(std::move(res));
        }
        if (noscript) conn.failed();
    }
}

}  // namespace gs
