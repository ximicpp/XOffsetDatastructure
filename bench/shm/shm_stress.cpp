// Trading plan V4: shared-memory publication (xbuffer_shm_publish.hpp)
// under load. One writer process keeps an order book state (a pool of
// orders and its XIdIndex, about 19 MB) and publishes it every period
// (save_compact_into into a slot: the (a) way); reader processes read the
// latest publication in place (lease) or copy it out, and check every read:
// head == tail, the order index finds sampled orders where they are, and,
// every few reads, the sum over the whole pool. A read that fails a check
// is torn; one older than the reader's previous read is stale. Record only.
//
//   shm_stress [--seconds S] [--readers N] [--lease N] [--period-us P]
//              [--slots K] [--orders N] [--changes C] [--full-every F]
//              [--reader-pause-us P] [--crash none|writer|reader|churn]
//
// --lease N of the N readers read in place, the others copy; a reader
// pauses P us between reads (0: back to back). --crash writer
// kills the writer again and again, every other time in the middle of a
// write (half a slot written), and starts a new one each time, which takes
// the region over, copies the latest publication and goes on; the readers
// must see no torn and no older state, and the latest slot must be complete
// after every kill. --crash reader starts a reader that takes a lease and
// keeps it, kills it, and measures how long the writer (which looks every
// 100 ms) takes to clear its entry. --crash churn keeps three short-lived
// lease readers coming and going (opened, read, closed, or killed while they
// read) and the writer reaps at every publication: entries are freed and
// taken again all the time, under leases. Prints one JSON line; exit 1 on a
// failure.
#include "xbuffer.hpp"
#include "xbuffer_shm_publish.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <csignal>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <optional>
#include <random>
#include <string>
#include <thread>
#include <vector>

#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

namespace xo = xbuffer;

namespace shm_bench {
struct Order {
    std::uint64_t id;  // 0: a free slot
    std::int64_t price;
    std::uint32_t qty;
    std::uint32_t side;
    std::uint64_t ts;
};
struct Book {
    std::uint64_t head;  // the publication's number
    std::uint64_t live;
    xo::XVector<Order> pool;
    xo::XIdIndex index;
    std::uint64_t sum;   // sum of id * qty + price over live orders
    std::uint64_t tail;  // = head
};
} // namespace shm_bench
XBUFFER_RECORD(shm_bench::Order, id, price, qty, side, ts)
XBUFFER_RECORD(shm_bench::Book, head, live, pool, index, sum, tail)
XBUFFER_REGISTER_SCHEMA_NAME(shm_bench::Book, "bench.shm.Book")

namespace {
using shm_bench::Book;
using shm_bench::Order;
using Pub = xo::XShmPublisher<Book>;
using Rd = xo::XShmReader<Book>;

struct Args {
    double seconds = 10;
    int readers = 4;
    int lease = 2;
    long period_us = 10000;
    std::uint32_t slots = 3;
    std::uint32_t orders = 280000;
    std::uint32_t changes = 2000;
    std::uint32_t full_every = 16;
    long reader_pause_us = 0;
    std::string crash = "none";
    std::string name;
};

std::uint64_t now_ns() {
    timespec ts{};
    ::clock_gettime(CLOCK_MONOTONIC, &ts);
    return std::uint64_t(ts.tv_sec) * 1000000000ull + std::uint64_t(ts.tv_nsec);
}

volatile std::sig_atomic_t stop_flag = 0;
void on_term(int) { stop_flag = 1; }

struct Hist {
    std::vector<std::uint64_t> v;
    void add(std::uint64_t x) { v.push_back(x); }
    std::uint64_t q(double p) {
        if (v.empty()) return 0;
        std::sort(v.begin(), v.end());
        return v[std::min(v.size() - 1, std::size_t(p * double(v.size())))];
    }
};

auto key_of(const Book& b) {
    return [&b](std::uint32_t pos) { return pos < b.pool.size() ? b.pool[pos].id : xo::XIdIndex::no_id; };
}
std::uint64_t term(const Order& o) { return o.id * o.qty + std::uint64_t(o.price); }

// ---- writer -------------------------------------------------------------------
struct Writer {
    xo::XBuffer<Book> buf;
    std::mt19937_64 rng{std::random_device{}()};
    std::uint64_t next_id = 1;
    std::vector<std::uint32_t> free_slots, held;

    void fresh(const Args& a) {
        const std::uint32_t slots = a.orders + a.orders / 4;
        buf = xo::XBuffer<Book>::create(std::size_t(1) << 26,
                                        xo::maximum_capacity(std::size_t(1) << 30).with_growth(xo::XGrowPolicy::Automatic));
        (void)buf.edit([&](Book& b) {
            b.pool.resize(slots);
            b.index.reserve(slots, key_of(b));
            const auto k = key_of(b);
            for (std::uint32_t p = 0; p < a.orders; ++p) add(b, p, k);
            for (std::uint32_t p = a.orders; p < slots; ++p) free_slots.push_back(p);
        });
    }
    // A writer that takes over: the latest publication is its state.
    bool resume(Rd& rd) {
        if (!rd.copy_into(buf)) return false;
        Book& b = buf.plain_root();
        for (std::uint32_t p = 0; p < b.pool.size(); ++p) {
            if (b.pool[p].id == 0) free_slots.push_back(p);
            else held.push_back(p), next_id = std::max(next_id, b.pool[p].id + 1);
        }
        return true;
    }
    template <class K>
    void add(Book& b, std::uint32_t p, const K& k) {
        Order& o = b.pool[p];
        o = Order{next_id++, std::int64_t(1000 + rng() % 1000), std::uint32_t(1 + rng() % 500), std::uint32_t(rng() & 1), now_ns()};
        b.index.insert(o.id, p, k);
        b.sum += term(o);
        ++b.live;
        held.push_back(p);
    }
    // c changes: a cancel and an add, or a quantity change.
    void step(std::uint32_t c) {
        (void)buf.edit([&](Book& b) {
            const auto k = key_of(b);
            for (std::uint32_t i = 0; i < c; ++i) {
                const std::size_t at = rng() % held.size();
                const std::uint32_t p = held[at];
                Order& o = b.pool[p];
                if (rng() % 4 == 0) {
                    b.sum -= term(o);
                    o.qty = std::uint32_t(1 + rng() % 500);
                    b.sum += term(o);
                    continue;
                }
                b.sum -= term(o);
                (void)b.index.erase(o.id, k);
                o = Order{};
                --b.live;
                held[at] = held.back();
                held.pop_back();
                free_slots.push_back(p);
                const std::size_t f = rng() % free_slots.size();
                const std::uint32_t q = free_slots[f];
                free_slots[f] = free_slots.back();
                free_slots.pop_back();
                add(b, q, k);
            }
            ++b.head;
            b.tail = b.head;
        });
    }
};

int run_writer(const Args& a, bool create, long die_at, int ready_fd, int out_fd) {
    std::signal(SIGTERM, on_term);
    Writer w;
    xo::XResult<Pub> pub = create ? Pub::create(a.name, {a.slots, 64, 24u << 20}) : Pub::open(a.name);
    if (!pub) {
        std::fprintf(stderr, "writer: %s\n", pub.error().message.c_str());
        return 2;
    }
    if (create) {
        w.fresh(a);
    } else {
        auto rd = Rd::open(a.name);
        if (!rd || !w.resume(*rd)) {
            std::fprintf(stderr, "writer: cannot resume\n");
            return 2;
        }
    }
    Hist publish_ns, step_ns;
    std::uint64_t reaped = 0, last_reap = now_ns(), reap_at = 0;
    const std::uint64_t period = std::uint64_t(a.period_us) * 1000;
    std::uint64_t next = now_ns();
    bool signalled = false;
    std::uint64_t bytes = 0;
    while (!stop_flag) {
        const std::uint64_t t0 = now_ns();
        w.step(a.changes);
        const std::uint64_t t1 = now_ns();
        if (die_at > 0 && long(pub->published()) >= die_at) {
            // Killed in the middle of a write: half a slot written, the rest garbage.
            (void)pub->publish_with([&](std::span<std::byte> out) -> xo::XResult<std::size_t> {
                auto size = w.buf.try_save_compact_into(std::span<char>(reinterpret_cast<char*>(out.data()), out.size()));
                if (size) std::memset(out.data() + *size / 2, 0xab, *size - *size / 2);
                std::raise(SIGKILL);
                return std::size_t(0);
            });
        }
        auto p = pub->publish(w.buf);
        const std::uint64_t t2 = now_ns();
        if (!p) {
            std::fprintf(stderr, "writer: %s\n", p.error().message.c_str());
            return 3;
        }
        step_ns.add(t1 - t0);
        if (p->published) publish_ns.add(t2 - t1), bytes = p->bytes;
        if (!signalled) {
            const char c = 1;
            if (::write(ready_fd, &c, 1) != 1) return 4;
            signalled = true;
        }
        // The check period of leases: every 100 ms (and on every skip, inside publish).
        if (a.crash == "churn") {
            // Readers come and go all the time: reap at every publication.
            if (const std::size_t r = pub->reap()) reaped += r, reap_at = t2;
        } else if (t2 - last_reap >= 100000000ull) {
            if (const std::size_t r = pub->reap()) reaped += r, reap_at = t2;
            last_reap = t2;
        }
        next += period;
        const std::uint64_t t = now_ns();
        if (next > t) {
            const std::uint64_t d = next - t;
            timespec ts{time_t(d / 1000000000ull), long(d % 1000000000ull)};
            ::nanosleep(&ts, nullptr);
        } else {
            next = t;
        }
    }
    char line[512];
    const int n = std::snprintf(line, sizeof line,
                                "{\"published\":%llu,\"skipped\":%llu,\"publish_p50_ns\":%llu,\"publish_p99_ns\":%llu,"
                                "\"publish_max_ns\":%llu,\"step_p50_ns\":%llu,\"reaped\":%llu,\"reap_at_ns\":%llu,\"bytes\":%llu}\n",
                                (unsigned long long)pub->published(), (unsigned long long)pub->skipped(),
                                (unsigned long long)publish_ns.q(0.5), (unsigned long long)publish_ns.q(0.99),
                                (unsigned long long)publish_ns.q(1.0), (unsigned long long)step_ns.q(0.5),
                                (unsigned long long)reaped, (unsigned long long)reap_at,
                                (unsigned long long)bytes);
    if (::write(out_fd, line, std::size_t(n)) != n) return 4;
    return 0;
}

// ---- readers ------------------------------------------------------------------
struct Seen {
    bool whole = true;
    std::uint64_t n = 0;
};
// The checks of one read; full: the sum over the pool too.
Seen look(const Book& b, std::mt19937_64& rng, bool full) {
    Seen s;
    s.n = b.head;
    if (b.head != b.tail || b.pool.empty()) return {false, s.n};
    const auto k = key_of(b);
    for (int i = 0; i < 16; ++i) {
        const std::uint32_t p = std::uint32_t(rng() % b.pool.size());
        const std::uint64_t id = b.pool[p].id;
        if (id != 0 && b.index.find(id, k) != p) return {false, s.n};
    }
    if (full) {
        std::uint64_t sum = 0, live = 0;
        for (const Order& o : b.pool)
            if (o.id != 0) sum += term(o), ++live;
        if (sum != b.sum || live != b.live) return {false, s.n};
    }
    return s;
}

int run_reader(const Args& a, bool lease, int out_fd, long hold_ms) {
    std::signal(SIGTERM, on_term);
    auto rd = Rd::open(a.name);
    if (!rd) {
        std::fprintf(stderr, "reader: %s\n", rd.error().message.c_str());
        return 2;
    }
    std::mt19937_64 rng{std::random_device{}()};
    xo::XBuffer<Book> copy;
    Hist first_ns;  // from the call to the first field read
    std::uint64_t reads = 0, torn = 0, stale = 0, errors = 0, full = 0, last = 0;
    while (!stop_flag) {
        Seen s;
        const bool all = reads % a.full_every == 0;
        const std::uint64_t t0 = now_ns();
        if (lease) {
            auto st = rd->read([&](const xo::XView<Book>& v) {
                const std::uint64_t head = v->head;
                first_ns.add(now_ns() - t0);
                s = look(*v, rng, all);
                s.n = head;
                if (hold_ms > 0) ::usleep(useconds_t(hold_ms * 1000));  // a reader that holds its lease (--crash reader)
            });
            if (!st) ++errors;
        } else {
            if (!rd->copy_into(copy)) {
                ++errors;
            } else {
                first_ns.add(now_ns() - t0);
                s = look(copy.plain_root(), rng, all);
            }
        }
        if (a.reader_pause_us > 0) ::usleep(useconds_t(a.reader_pause_us));
        if (!s.whole) ++torn;
        if (s.n < last) ++stale;
        last = std::max(last, s.n);
        full += all;
        ++reads;
    }
    char line[512];
    const int n = std::snprintf(line, sizeof line,
                                "{\"mode\":\"%s\",\"reads\":%llu,\"full_checks\":%llu,\"torn\":%llu,\"stale\":%llu,\"errors\":%llu,"
                                "\"first_p50_ns\":%llu,\"first_p99_ns\":%llu,\"last\":%llu}\n",
                                lease ? "lease" : "copy", (unsigned long long)reads, (unsigned long long)full,
                                (unsigned long long)torn, (unsigned long long)stale, (unsigned long long)errors,
                                (unsigned long long)first_ns.q(0.5), (unsigned long long)first_ns.q(0.99),
                                (unsigned long long)last);
    if (::write(out_fd, line, std::size_t(n)) != n) return 4;
    return 0;
}

// A short-lived lease reader (--crash churn): opens, reads up to `reads`
// times, closes, unless it is killed first. Exit 3 on a torn or older read.
int run_churn(const Args& a, std::uint64_t seed, std::uint32_t reads) {
    std::optional<Rd> rd;
    for (int i = 0; i < 1000 && !rd; ++i) {
        auto r = Rd::open(a.name);
        if (r) rd.emplace(std::move(*r));
        else ::usleep(1000);
    }
    if (!rd) return 4;
    std::mt19937_64 rng{seed};
    std::uint64_t last = 0;
    for (std::uint32_t i = 0; i < reads; ++i) {
        Seen s;
        auto st = rd->read([&](const xo::XView<Book>& v) { s = look(*v, rng, i % a.full_every == 0); });
        if (!st) return 4;
        if (!s.whole || s.n < last) return 3;
        last = s.n;
    }
    return 0;
}

// ---- the run ------------------------------------------------------------------
std::string drain(int fd) {
    std::string out;
    char b[4096];
    for (ssize_t n; (n = ::read(fd, b, sizeof b)) > 0;) out.append(b, std::size_t(n));
    return out;
}

struct Child {
    pid_t pid = -1;
    int out = -1;
};

// A look at the region from outside (the bench only): the layout of
// xbuffer_shm_publish.hpp's shm_detail.
struct Region {
    xo::shm_detail::Mapping m;
    std::uint32_t odd_slots() const {
        std::uint32_t n = 0;
        for (std::uint32_t s = 0; s < m.header().slots; ++s) n += (m.slot(s).generation.load() & 1u) != 0;
        return n;
    }
    bool latest_complete() const {
        const std::uint64_t latest = m.header().latest.load();
        return latest != 0 && (m.slot(latest - 1u).generation.load() & 1u) == 0;
    }
    int entry_of(pid_t pid) const {
        for (std::uint32_t i = 0; i < m.header().readers; ++i)
            if (m.reader(i).pid.load() == std::uint64_t(pid)) return int(i);
        return -1;
    }
};

int main_run(Args a) {
    a.name = "xb_shm_stress_" + std::to_string(::getpid());
    (void)Pub::remove(a.name);
    int ready[2];
    if (::pipe(ready) != 0) return 2;
    std::mt19937_64 rng{std::random_device{}()};
    auto spawn = [&](auto&& body) {
        int out[2];
        if (::pipe(out) != 0) std::exit(2);
        const pid_t pid = ::fork();
        if (pid == 0) {
            ::close(out[0]);
            const int rc = body(out[1]);
            ::_exit(rc);
        }
        ::close(out[1]);
        return Child{pid, out[0]};
    };
    char c;
    const long first_die = a.crash == "writer" ? long(20 + rng() % 60) : 0;
    Child writer = spawn([&](int fd) { return run_writer(a, true, first_die, ready[1], fd); });
    if (::read(ready[0], &c, 1) != 1) return 2;
    auto opened = xo::shm_detail::open_region<Book>(a.name);
    if (!opened) return 2;
    Region region{std::move(*opened)};
    std::vector<Child> readers;
    for (int r = 0; r < a.readers; ++r)
        readers.push_back(spawn([&, r](int fd) { return run_reader(a, r < a.lease, fd, 0); }));

    const std::uint64_t start = now_ns(), end = start + std::uint64_t(a.seconds * 1e9);
    std::uint64_t kills = 0, mid_write = 0, odd_left = 0, latest_bad = 0, reader_kills = 0, reap_max_ns = 0, reap_sum_ns = 0,
                  reap_missed = 0, churn_started = 0, churn_closed = 0, churn_killed = 0, churn_failed = 0;
    std::string writers_out;
    bool bad = false;
    if (a.crash == "writer") {
        // Kill the writer: every other time in the middle of a write (it
        // writes half a slot and kills itself), otherwise at a random moment
        // from here. A new writer takes the region over each time.
        long die = first_die;
        while (die > 0 || now_ns() + 3000000000ull < end) {
            const bool in_write = die > 0;
            if (!in_write) {
                ::usleep(useconds_t(500000 + rng() % 1000000));
                ::kill(writer.pid, SIGKILL);
            }
            int st = 0;
            ::waitpid(writer.pid, &st, 0);
            if (!WIFSIGNALED(st) || WTERMSIG(st) != SIGKILL) bad = true;
            writers_out += drain(writer.out);
            ::close(writer.out);
            ++kills;
            mid_write += in_write;
            const std::uint32_t odd = region.odd_slots();
            odd_left += odd;
            if (in_write && odd == 0) bad = true;
            latest_bad += !region.latest_complete();
            // The last writer runs to the end.
            die = !in_write && now_ns() + 3000000000ull < end ? long(20 + rng() % 60) : 0;
            writer = spawn([&, die](int fd) { return run_writer(a, false, die, ready[1], fd); });
            if (::read(ready[0], &c, 1) != 1) return 2;
        }
    } else if (a.crash == "churn") {
        // Three short-lived lease readers at a time, each opening, reading
        // 50 to 2,050 times and closing, or killed 1 to 30 ms in; the writer
        // reaps at every publication.
        struct Churner {
            Child c;
            std::uint64_t kill_at = 0;
        };
        std::vector<Churner> pool(3);
        auto start_one = [&](Churner& ch) {
            const std::uint64_t seed = rng();
            const std::uint32_t reads = std::uint32_t(50 + rng() % 2000);
            ch.c = spawn([&a, seed, reads](int) { return run_churn(a, seed, reads); });
            ::close(ch.c.out);
            ch.kill_at = rng() % 2 ? now_ns() + 1000000ull + rng() % 29000000ull : 0;
            ++churn_started;
        };
        for (Churner& ch : pool) start_one(ch);
        while (now_ns() + 1000000000ull < end) {
            ::usleep(500);
            for (Churner& ch : pool) {
                if (ch.kill_at != 0 && now_ns() >= ch.kill_at) {
                    ::kill(ch.c.pid, SIGKILL);
                    ch.kill_at = 0;
                }
                int st = 0;
                if (::waitpid(ch.c.pid, &st, WNOHANG) != ch.c.pid) continue;
                if (WIFSIGNALED(st) && WTERMSIG(st) == SIGKILL) ++churn_killed;
                else if (WIFEXITED(st) && WEXITSTATUS(st) == 0) ++churn_closed;
                else ++churn_failed;
                start_one(ch);
            }
        }
        for (Churner& ch : pool) {
            ::kill(ch.c.pid, SIGKILL);
            int st = 0;
            ::waitpid(ch.c.pid, &st, 0);
            if (WIFEXITED(st) && WEXITSTATUS(st) != 0) ++churn_failed;
        }
    } else if (a.crash == "reader") {
        // A reader that takes a lease and keeps it, killed while it holds
        // it; the writer's check (every 100 ms) must clear its entry.
        while (now_ns() + 2000000000ull < end) {
            Child holder = spawn([&](int fd) { return run_reader(a, true, fd, 60000); });
            int entry = -1;
            for (int i = 0; i < 2000 && (entry < 0 || region.m.reader(std::size_t(entry)).lease.load() == 0); ++i) {
                entry = region.entry_of(holder.pid);
                ::usleep(1000);
            }
            ::usleep(useconds_t(200000 + rng() % 300000));
            const bool leased = entry >= 0 && region.m.reader(std::size_t(entry)).lease.load() != 0;
            ::kill(holder.pid, SIGKILL);
            const std::uint64_t killed = now_ns();
            int st = 0;
            ::waitpid(holder.pid, &st, 0);
            ::close(holder.out);
            ++reader_kills;
            if (!leased) {
                bad = true;
                continue;
            }
            std::uint64_t cleared = 0;
            while (now_ns() - killed < 2000000000ull) {
                if (region.m.reader(std::size_t(entry)).pid.load() != std::uint64_t(holder.pid)) {
                    cleared = now_ns();
                    break;
                }
                ::usleep(200);
            }
            if (cleared == 0) {
                ++reap_missed;
                continue;
            }
            reap_max_ns = std::max(reap_max_ns, cleared - killed);
            reap_sum_ns += cleared - killed;
            ::usleep(useconds_t(300000 + rng() % 300000));
        }
    }
    while (now_ns() < end) ::usleep(100000);
    ::kill(writer.pid, SIGTERM);
    int st = 0;
    ::waitpid(writer.pid, &st, 0);
    if (!WIFEXITED(st) || WEXITSTATUS(st) != 0) bad = true;
    writers_out += drain(writer.out);
    for (Child& r : readers) ::kill(r.pid, SIGTERM);
    std::string readers_out;
    for (Child& r : readers) {
        ::waitpid(r.pid, &st, 0);
        if (!WIFEXITED(st) || WEXITSTATUS(st) != 0) bad = true;
        readers_out += drain(r.out);
    }
    region.m.reset();
    (void)Pub::remove(a.name);
    // A reader that saw a torn or older state, or an error, fails the run.
    for (const char* key : {"\"torn\":", "\"stale\":", "\"errors\":"})
        for (std::size_t at = readers_out.find(key); at != std::string::npos; at = readers_out.find(key, at + 1))
            if (readers_out[at + std::strlen(key)] != '0') bad = true;
    auto join = [](const std::string& lines) {
        std::string out = "[";
        std::size_t from = 0;
        bool first = true;
        for (std::size_t nl; (nl = lines.find('\n', from)) != std::string::npos; from = nl + 1) {
            if (!first) out += ",";
            out += lines.substr(from, nl - from);
            first = false;
        }
        return out + "]";
    };
    std::printf("{\"seconds\":%.1f,\"readers\":%d,\"lease\":%d,\"period_us\":%ld,\"slots\":%u,\"orders\":%u,\"changes\":%u,"
                "\"full_every\":%u,\"reader_pause_us\":%ld,\"crash\":\"%s\",\"writer_kills\":%llu,\"killed_in_write\":%llu,\"odd_slots_after_kills\":%llu,"
                "\"latest_incomplete_after_kills\":%llu,\"reader_kills\":%llu,\"reap_mean_ms\":%.2f,\"reap_max_ms\":%.2f,"
                "\"reap_missed\":%llu,\"churn_started\":%llu,\"churn_closed\":%llu,\"churn_killed\":%llu,\"churn_failed\":%llu,"
                "\"writers\":%s,\"reader_runs\":%s,\"ok\":%s}\n",
                a.seconds, a.readers, a.lease, a.period_us, a.slots, a.orders, a.changes, a.full_every, a.reader_pause_us, a.crash.c_str(),
                (unsigned long long)kills, (unsigned long long)mid_write, (unsigned long long)odd_left,
                (unsigned long long)latest_bad, (unsigned long long)reader_kills,
                reader_kills > reap_missed ? double(reap_sum_ns) / double(reader_kills - reap_missed) / 1e6 : 0.0,
                double(reap_max_ns) / 1e6, (unsigned long long)reap_missed, (unsigned long long)churn_started,
                (unsigned long long)churn_closed, (unsigned long long)churn_killed, (unsigned long long)churn_failed,
                join(writers_out).c_str(), join(readers_out).c_str(),
                bad || reap_missed || latest_bad || churn_failed ? "false" : "true");
    return bad || reap_missed || latest_bad || churn_failed ? 1 : 0;
}
} // namespace

int main(int argc, char** argv) {
    Args a;
    for (int i = 1; i + 1 < argc; i += 2) {
        const std::string k = argv[i], v = argv[i + 1];
        if (k == "--seconds") a.seconds = std::atof(v.c_str());
        else if (k == "--readers") a.readers = std::atoi(v.c_str());
        else if (k == "--lease") a.lease = std::atoi(v.c_str());
        else if (k == "--period-us") a.period_us = std::atol(v.c_str());
        else if (k == "--slots") a.slots = std::uint32_t(std::atoi(v.c_str()));
        else if (k == "--orders") a.orders = std::uint32_t(std::atoi(v.c_str()));
        else if (k == "--changes") a.changes = std::uint32_t(std::atoi(v.c_str()));
        else if (k == "--reader-pause-us") a.reader_pause_us = std::atol(v.c_str());
        else if (k == "--full-every") a.full_every = std::uint32_t(std::max(1, std::atoi(v.c_str())));
        else if (k == "--crash") a.crash = v;
        else {
            std::fprintf(stderr, "unknown argument %s\n", k.c_str());
            return 2;
        }
    }
    return main_run(a);
}
