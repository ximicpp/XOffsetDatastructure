// XShmPublisher / XShmReader (xbuffer_shm_publish.hpp; docs/USER_GUIDE.md
// section 9, "Shared memory publication"). Linux and macOS.
//
//   basic:     publish, a lease read and a copy read see the state; nothing
//              published yet is no_root; a wire larger than a slot is refused;
//   schema:    a reader of another root type, or of another schema of the
//              same root (a field more), is refused at open, and so is a
//              writer's takeover; a name that is no region;
//   leases:    the writer never takes a leased slot: with two leases held
//              (K = 3) a publication is skipped, and a lease's view keeps
//              its bytes while the writer publishes around it;
//   entries:   every reader entry taken refuses the next reader; closing
//              gives the entry back;
//   writer:    a second writer is refused while the first runs; a writer
//              killed mid-write (a child process) leaves latest on the last
//              complete publication, and a new writer takes the region over
//              and reuses the slot;
//   reader:    a reader killed holding a lease (a child process): reap()
//              clears its entry and the writer gets the slot back;
//   threads:   a writer thread and four reader threads (two lease, two
//              copy) for a few thousand publications: every read sees one
//              publication whole (built for ThreadSanitizer too).
#include "../xbuffer.hpp"
#include "../xbuffer_shm_publish.hpp"

#if defined(_WIN32)
int main() { return 0; }
#else

#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <random>
#include <string>
#include <thread>
#include <vector>

#include <sys/wait.h>
#include <unistd.h>

namespace xo = xbuffer;

namespace shm_test {
struct Order {
    std::uint64_t id;  // 0: a free slot
    std::uint64_t qty;
};
// head and tail carry the publication's number; sum is the sum of id * qty
// over the pool; a torn read shows as a disagreement.
struct State {
    std::uint64_t head;
    xo::XVector<Order> pool;
    xo::XIdIndex index;
    std::uint64_t sum;
    std::uint64_t tail;
};
struct Other {
    std::uint64_t head;
    std::uint64_t tail;
};
// The same root (its schema name) in another version: a field more.
struct StateV2 {
    std::uint64_t head;
    xo::XVector<Order> pool;
    xo::XIdIndex index;
    std::uint64_t sum;
    std::uint64_t level;
    std::uint64_t tail;
};
} // namespace shm_test
XBUFFER_RECORD(shm_test::Order, id, qty)
XBUFFER_RECORD(shm_test::State, head, pool, index, sum, tail)
XBUFFER_RECORD(shm_test::Other, head, tail)
XBUFFER_RECORD(shm_test::StateV2, head, pool, index, sum, level, tail)
XBUFFER_REGISTER_SCHEMA_NAME(shm_test::State, "test.shm.State")
XBUFFER_REGISTER_SCHEMA_NAME(shm_test::StateV2, "test.shm.State")
XBUFFER_REGISTER_SCHEMA_NAME(shm_test::Other, "test.shm.Other")

namespace {
using shm_test::Order;
using shm_test::State;
using Pub = xo::XShmPublisher<State>;
using Rd = xo::XShmReader<State>;

void need(bool ok, const std::string& what) {
    if (ok) return;
    std::fprintf(stderr, "FAIL: %s\n", what.c_str());
    std::exit(1);
}
template <class R>
void need_ok(const R& r, const std::string& what) {
    if (r) return;
    std::fprintf(stderr, "FAIL: %s: %s\n", what.c_str(), r.error().message.c_str());
    std::exit(1);
}

std::string region(const char* what) { return "xb_test_shm_" + std::to_string(::getpid()) + "_" + what; }

auto key_of(const State& s) {
    return [&s](std::uint32_t pos) { return pos < s.pool.size() ? s.pool[pos].id : xo::XIdIndex::no_id; };
}

// The writer's state: a pool of orders, changed a little per publication.
struct Source {
    xo::XBuffer<State> buf;
    std::mt19937_64 rng;
    std::uint64_t next_id = 1;
    std::uint64_t n = 0;
    explicit Source(std::uint64_t seed, std::uint32_t slots = 4096)
        : buf(xo::XBuffer<State>::create(std::size_t(1) << 20,
                                         xo::maximum_capacity(std::size_t(1) << 26).with_growth(xo::XGrowPolicy::Automatic))),
          rng(seed) {
        need(buf.edit([&](State& s) {
                 s.pool.resize(slots);
                 s.index.reserve(slots, key_of(s));
             }),
             "source: setup");
    }
    // Some inserts and erases, then head = tail = ++n.
    void step(int changes = 64) {
        need(buf.edit([&](State& s) {
                    const auto k = key_of(s);
                    for (int c = 0; c < changes; ++c) {
                        const std::uint32_t pos = static_cast<std::uint32_t>(rng() % s.pool.size());
                        Order& o = s.pool[pos];
                        if (o.id == 0) {
                            o.id = next_id++;
                            o.qty = 1 + rng() % 1000;
                            s.sum += o.id * o.qty;
                            s.index.insert(o.id, pos, k);
                        } else {
                            s.sum -= o.id * o.qty;
                            (void)s.index.erase(o.id, k);
                            o = Order{};
                        }
                    }
                    ++n;
                    s.head = n;
                    s.tail = n;
                }),
             "source: step");
    }
};

// A read that is whole: head == tail, the sum over the pool, and every
// order found where it is.
bool whole(const State& s, std::uint64_t& n) {
    if (s.head != s.tail) return false;
    std::uint64_t sum = 0;
    const auto k = key_of(s);
    for (std::uint32_t pos = 0; pos < s.pool.size(); ++pos) {
        const Order& o = s.pool[pos];
        if (o.id == 0) continue;
        sum += o.id * o.qty;
        if (s.index.find(o.id, k) != pos) return false;
    }
    n = s.head;
    return sum == s.sum;
}

void basic_case() {
    const std::string name = region("basic");
    (void)Pub::remove(name);
    auto pub = Pub::create(name, {3, 8, std::size_t(1) << 20});
    need_ok(pub, "basic: create");
    auto rd = Rd::open(name);
    need_ok(rd, "basic: open");
    need(!rd->read([](const xo::XView<State>&) {}) &&
             rd->read([](const xo::XView<State>&) {}).error().code == xo::XErrc::no_root,
         "basic: nothing published is no_root");
    Source src(1);
    for (int i = 0; i < 10; ++i) {
        src.step();
        auto p = pub->publish(src.buf);
        need_ok(p, "basic: publish");
        need(p->published && p->generation % 2 == 0, "basic: published, even generation");
        std::uint64_t n = 0;
        need_ok(rd->read([&](const xo::XView<State>& v) { need(whole(*v, n), "basic: lease read whole"); }), "basic: read");
        need(n == src.n && rd->generation() == p->generation, "basic: the lease read sees the latest");
        xo::XBuffer<State> copy;
        need_ok(rd->copy_into(copy), "basic: copy");
        need(whole(copy.plain_root(), n) && n == src.n, "basic: the copy is the latest");
    }
    need(pub->published() == 10 && pub->skipped() == 0, "basic: counters");
    // A slot too small for the wire.
    const std::string small = region("small");
    (void)Pub::remove(small);
    auto tiny = Pub::create(small, {3, 8, 256});
    need_ok(tiny, "basic: create small");
    auto big = tiny->publish(src.buf);
    need(!big && big.error().code == xo::XErrc::capacity_exceeded, "basic: a wire larger than a slot");
    need_ok(Pub::remove(small), "basic: remove small");
    // An existing name is refused by create.
    need(!Pub::create(name, {3, 8, 4096}), "basic: create of an existing region");
    need_ok(Pub::remove(name), "basic: remove");
    std::printf("  basic: 10 publications, lease and copy reads whole\n");
}

void schema_case() {
    const std::string name = region("schema");
    (void)Pub::remove(name);
    auto pub = Pub::create(name, {3, 4, 4096});
    need_ok(pub, "schema: create");
    auto other = xo::XShmReader<shm_test::Other>::open(name);
    need(!other && other.error().code == xo::XErrc::root_type_mismatch, "schema: a reader of another root type is refused");
    auto v2 = xo::XShmReader<shm_test::StateV2>::open(name);
    need(!v2 && v2.error().code == xo::XErrc::schema_mismatch, "schema: a reader of another schema of the root is refused");
    auto writer2 = xo::XShmPublisher<shm_test::StateV2>::open(name);
    need(!writer2 && writer2.error().code == xo::XErrc::schema_mismatch, "schema: so is a writer");
    auto none = Rd::open(region("missing"));
    need(!none, "schema: no region");
    need_ok(Pub::remove(name), "schema: remove");
    std::printf("  schema: another root type refused (%s), another schema refused (%s)\n", other.error().message.c_str(),
                v2.error().message.c_str());
}

void leases_case() {
    const std::string name = region("leases");
    (void)Pub::remove(name);
    auto pub = Pub::create(name, {3, 8, std::size_t(1) << 20});
    need_ok(pub, "leases: create");
    auto a = Rd::open(name);
    auto b = Rd::open(name);
    need_ok(a, "leases: open a");
    need_ok(b, "leases: open b");
    Source src(2);
    src.step();
    need_ok(pub->publish(src.buf), "leases: first");
    std::uint64_t skipped_inside = 0;
    need_ok(a->read([&](const xo::XView<State>& va) {
                const std::uint64_t na = va->head;
                // The writer publishes past A's slot; B leases the new latest.
                src.step();
                auto p1 = pub->publish(src.buf);
                need(p1 && p1->published, "leases: one free slot past A's");
                need_ok(b->read([&](const xo::XView<State>& vb) {
                            need(vb->head == src.n, "leases: B reads the latest");
                            src.step();
                            auto p2 = pub->publish(src.buf);
                            need(p2 && p2->published, "leases: the third slot");
                            // A and B hold the two other slots: skipped.
                            src.step();
                            auto p3 = pub->publish(src.buf);
                            need(p3 && !p3->published, "leases: skipped while two leases hold");
                            skipped_inside = pub->skipped();
                            std::uint64_t n = 0;
                            need(whole(*vb, n) && n == src.n - 2, "leases: B's view intact");
                        }),
                        "leases: read b");
                std::uint64_t n = 0;
                need(whole(*va, n) && n == na, "leases: A's view intact after three publications");
            }),
            "leases: read a");
    need(skipped_inside == 1, "leases: one skip");
    src.step();
    auto p = pub->publish(src.buf);
    need(p && p->published, "leases: free again after the leases end");
    need_ok(Pub::remove(name), "leases: remove");
    std::printf("  leases: skipped with two leases held, views intact\n");
}

void entries_case() {
    const std::string name = region("entries");
    (void)Pub::remove(name);
    auto pub = Pub::create(name, {3, 2, 4096});
    need_ok(pub, "entries: create");
    {
        auto a = Rd::open(name);
        auto b = Rd::open(name);
        need_ok(a, "entries: a");
        need_ok(b, "entries: b");
        auto c = Rd::open(name);
        need(!c && c.error().code == xo::XErrc::capacity_exceeded, "entries: the third reader is refused");
    }
    auto d = Rd::open(name);
    need_ok(d, "entries: an entry given back is taken again");
    need_ok(Pub::remove(name), "entries: remove");
    std::printf("  entries: full table refused, entries given back\n");
}

void writer_case() {
    const std::string name = region("writer");
    (void)Pub::remove(name);
    Source src(3);
    std::uint64_t first_n = 0;
    {
        auto pub = Pub::create(name, {3, 8, std::size_t(1) << 20});
        need_ok(pub, "writer: create");
        need(!Pub::open(name), "writer: a second writer is refused while the first runs");
        src.step();
        need_ok(pub->publish(src.buf), "writer: publish");
        first_n = src.n;
    }
    // A child takes the region over and dies in the middle of a write.
    src.step();
    const pid_t child = ::fork();
    if (child == 0) {
        auto pub = Pub::open(name);
        if (!pub) ::_exit(2);
        (void)pub->publish_with([&](std::span<std::byte> out) -> xo::XResult<std::size_t> {
            std::memset(out.data(), 0xAB, 4096);  // half a wire
            ::kill(::getpid(), SIGKILL);
            return std::size_t(0);
        });
        ::_exit(3);
    }
    int status = 0;
    need(::waitpid(child, &status, 0) == child && WIFSIGNALED(status) && WTERMSIG(status) == SIGKILL,
         "writer: the child died mid-write");
    auto rd = Rd::open(name);
    need_ok(rd, "writer: open after the crash");
    std::uint64_t n = 0;
    need_ok(rd->read([&](const xo::XView<State>& v) { need(whole(*v, n), "writer: whole after the crash"); }), "writer: read");
    need(n == first_n, "writer: latest is the last complete publication");
    // A new writer takes over (the old pid is gone) and publishes again.
    auto again = Pub::open(name);
    need_ok(again, "writer: takeover");
    for (int i = 0; i < 4; ++i) {
        src.step();
        auto p = again->publish(src.buf);
        need(p && p->published, "writer: publish after the takeover");
    }
    need_ok(rd->read([&](const xo::XView<State>& v) { need(whole(*v, n), "writer: whole after the takeover"); }), "writer: read 2");
    need(n == src.n, "writer: the new writer's latest");
    need_ok(Pub::remove(name), "writer: remove");
    std::printf("  writer: killed mid-write, latest kept, taken over\n");
}

void reader_case() {
    const std::string name = region("reader");
    (void)Pub::remove(name);
    auto pub = Pub::create(name, {3, 4, std::size_t(1) << 20});
    need_ok(pub, "reader: create");
    Source src(4);
    src.step();
    need_ok(pub->publish(src.buf), "reader: first");
    int ready[2];
    need(::pipe(ready) == 0, "reader: pipe");
    const pid_t child = ::fork();
    if (child == 0) {
        auto rd = Rd::open(name);
        if (!rd) ::_exit(2);
        (void)rd->read([&](const xo::XView<State>&) {
            const char c = 1;
            if (::write(ready[1], &c, 1) != 1) ::_exit(4);
            for (;;) ::pause();  // holds the lease until killed
        });
        ::_exit(3);
    }
    char c = 0;
    need(::read(ready[0], &c, 1) == 1, "reader: the child holds its lease");
    // A second lease from this process: with the child's, every slot but
    // the latest is held after one more publication.
    auto rd = Rd::open(name);
    need_ok(rd, "reader: open");
    src.step();
    need(pub->publish(src.buf)->published, "reader: past the child's slot");
    ::kill(child, SIGKILL);
    int status = 0;
    need(::waitpid(child, &status, 0) == child, "reader: wait");
    need(pub->reap() == 1, "reader: reap clears the dead reader's entry");
    need(pub->reap() == 0, "reader: once");
    // Every slot is usable again.
    for (int i = 0; i < 6; ++i) {
        src.step();
        need(pub->publish(src.buf)->published, "reader: publish after the reap");
    }
    need(pub->skipped() == 0, "reader: no skip");
    ::close(ready[0]);
    ::close(ready[1]);
    need_ok(Pub::remove(name), "reader: remove");
    std::printf("  reader: killed holding a lease, reaped\n");
}

void threads_case(int publications) {
    const std::string name = region("threads");
    (void)Pub::remove(name);
    auto pub = Pub::create(name, {4, 8, std::size_t(1) << 20});
    need_ok(pub, "threads: create");
    Source src(5, 1024);
    src.step();
    need_ok(pub->publish(src.buf), "threads: first");
    std::atomic<bool> done{false};
    std::atomic<std::uint64_t> torn{0}, reads{0};
    std::atomic<int> started{0};
    std::vector<std::thread> readers;
    for (int r = 0; r < 4; ++r) {
        readers.emplace_back([&, r] {
            auto rd = Rd::open(name);
            if (!rd) {
                ++torn;
                return;
            }
            xo::XBuffer<State> copy;
            std::uint64_t last = 0;
            ++started;
            while (!done.load(std::memory_order_relaxed)) {
                std::uint64_t n = 0;
                bool ok = true;
                if (r < 2) {
                    auto st = rd->read([&](const xo::XView<State>& v) { ok = whole(*v, n); });
                    ok = ok && static_cast<bool>(st);
                } else {
                    ok = static_cast<bool>(rd->copy_into(copy)) && whole(copy.plain_root(), n);
                }
                if (!ok || n < last) ++torn;
                last = n;
                ++reads;
            }
        });
    }
    while (started.load() != 4) std::this_thread::yield();
    // At least the publications asked for, and until the readers read a while.
    for (int i = 0; i < publications || reads.load(std::memory_order_relaxed) < 2000; ++i) {
        src.step(16);
        need_ok(pub->publish(src.buf), "threads: publish");
    }
    done = true;
    for (auto& t : readers) t.join();
    need(torn == 0, "threads: torn or stale reads: " + std::to_string(torn.load()));
    need_ok(Pub::remove(name), "threads: remove");
    std::printf("  threads: %llu publications (%llu skipped), %llu reads, none torn\n",
                static_cast<unsigned long long>(pub->published()),
                static_cast<unsigned long long>(pub->skipped()), static_cast<unsigned long long>(reads.load()));
}
} // namespace

int main(int argc, char** argv) {
    const int publications = argc > 1 ? std::atoi(argv[1]) : 4000;
    std::printf("test_shm_publish\n");
    basic_case();
    schema_case();
    leases_case();
    entries_case();
    writer_case();
    reader_case();
    threads_case(publications);
    std::printf("all passed\n");
    return 0;
}
#endif
