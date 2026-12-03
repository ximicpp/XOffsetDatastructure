#pragma once
// XShmPublisher and XShmReader: one writer process publishes an XBuffer's
// state to reader processes on the same machine through shared memory;
// readers read the latest complete publication in place (a lease) or copy
// it out. Experimental add-on (docs/USER_GUIDE.md section 9, "Shared memory
// publication"), not included by xbuffer.hpp. Linux and Apple systems (POSIX
// shared memory): XBUFFER_SHM_PUBLISH is 1 there; elsewhere (Windows,
// Android) it is 0 and the header declares nothing else. A region's name is
// at most 30 characters on macOS (its shm_open limit).
//
// The region: a header line (magic, layout version, the root type's id and
// schema hash as in the handshake, slot count K, reader count R, slot
// capacity, the latest slot, the publication counter, the writer's pid), R
// reader lines (pid, lease) and K slots (a line with the generation and the
// wire's size, then the wire: the bytes save_compact_into writes, 64-byte
// aligned). A reader whose root type or schema differs is refused at open.
//
// Generations: publication n writes its slot under generation 2n - 1 (odd:
// being written) and leaves it at 2n (even: complete), then points latest
// at it, so a generation names one publication of one slot. The writer
// never waits for a reader: it takes a slot that is not the latest and
// whose generation no reader leases; when there is none (readers hold every
// other slot) the publication is skipped and counted. A lease read stores
// the generation it reads as its lease and reads it again: the writer marks
// a slot odd before it looks at the leases, and gives the slot back if one
// names it, so one of the two always sees the other. A copy read takes no
// lease: it copies and reads the generation again (a sequence lock).
//
// Failures: a writer that dies mid-write leaves that slot odd and latest on
// the previous one; a new writer takes the region over (open) once the old
// pid is gone. A reader that dies holding a lease is found by reap() (the
// writer calls it when it finds no slot, and the program may call it on a
// timer): an entry whose pid no longer runs is freed. Only an entry's owner
// writes its lease; a lease counts while its entry has an owner.
//
// Use: an XShmReader is used by one thread at a time, and only in the
// process that opened it (a child forked from it would write the parent's
// lease). The writer and its readers share one PID namespace: whether a
// process runs is decided by its pid.
//
// Trust: the processes of one machine that open the region; a reader reads
// in place with XCheck::admit (the wire's framing, not its object graph).

#include "xbuffer.hpp"
#include "xbuffer_receiver.hpp"

#if !defined(XBUFFER_SHM_PUBLISH)
#if (defined(__linux__) && !defined(__ANDROID__)) || defined(__APPLE__)
#define XBUFFER_SHM_PUBLISH 1
#else
#define XBUFFER_SHM_PUBLISH 0
#endif
#endif

#if XBUFFER_SHM_PUBLISH

#include <atomic>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <span>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>

#include <fcntl.h>
#include <signal.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

#if defined(__SANITIZE_THREAD__)
#define XBUFFER_SHM_TSAN 1
#elif defined(__has_feature)
#if __has_feature(thread_sanitizer)
#define XBUFFER_SHM_TSAN 1
#endif
#endif

#if defined(XBUFFER_SHM_TSAN)
extern "C" void AnnotateIgnoreReadsBegin(const char* file, int line);
extern "C" void AnnotateIgnoreReadsEnd(const char* file, int line);
#endif

namespace xbuffer {
    namespace shm_detail {
        // "XBUFSHM1" in the byte order of the machine (the region never leaves it).
        inline constexpr std::uint64_t magic = 0x314d485346554258ull;
        inline constexpr std::uint16_t layout_version = 1;
        inline constexpr std::size_t line = 64;

        static_assert(std::atomic<std::uint64_t>::is_always_lock_free,
                      "the shared region needs lock-free 64-bit atomics");

        struct alignas(64) Header {
            std::atomic<std::uint64_t> magic;     // written last by the creator (release)
            std::uint16_t version;
            std::uint16_t slots;                  // K, at least 3
            std::uint16_t readers;                // R
            std::uint16_t reserved;
            std::uint64_t root_type_id;
            std::uint64_t schema_hash;
            std::uint64_t slot_capacity;          // wire bytes a slot holds, a multiple of 64
            std::atomic<std::uint64_t> latest;    // slot + 1 of the latest publication, 0: none yet
            std::atomic<std::uint64_t> sequence;  // publications begun
            std::atomic<std::uint64_t> writer;    // the writer's pid, 0: none
        };
        struct alignas(64) Reader {
            std::atomic<std::uint64_t> pid;    // 0: a free entry
            std::atomic<std::uint64_t> lease;  // the generation being read, 0: none
        };
        struct alignas(64) Slot {
            std::atomic<std::uint64_t> generation;  // odd: being written; 0: never written
            std::atomic<std::uint64_t> bytes;       // the wire's size
        };
        static_assert(sizeof(Header) == line && sizeof(Reader) == line && sizeof(Slot) == line);

        inline std::uint64_t region_bytes(std::uint64_t slots, std::uint64_t readers, std::uint64_t capacity) noexcept {
            return line + readers * line + slots * (line + capacity);
        }
        // "/name" for shm_open.
        inline std::string object_name(std::string_view name) {
            std::string out;
            if (name.empty() || name.front() != '/') out.push_back('/');
            out.append(name);
            return out;
        }
        inline XError os_error(const char* what, int err) {
            return XError{XErrc::out_of_storage, std::string(what) + ": " + std::strerror(err)};
        }
        inline bool pid_gone(std::uint64_t pid) noexcept {
            return pid != 0 && ::kill(static_cast<pid_t>(pid), 0) != 0 && errno == ESRCH;
        }
        inline std::uint64_t self() noexcept { return static_cast<std::uint64_t>(::getpid()); }

        // A mapped region; unmapped by its destructor.
        class Mapping {
        public:
            Mapping() = default;
            Mapping(void* base, std::size_t bytes) noexcept : base_(base), bytes_(bytes) {}
            Mapping(Mapping&& o) noexcept : base_(std::exchange(o.base_, nullptr)), bytes_(std::exchange(o.bytes_, 0)) {}
            Mapping& operator=(Mapping&& o) noexcept {
                if (this != &o) {
                    reset();
                    base_ = std::exchange(o.base_, nullptr);
                    bytes_ = std::exchange(o.bytes_, 0);
                }
                return *this;
            }
            ~Mapping() { reset(); }
            void reset() noexcept {
                if (base_ != nullptr) ::munmap(base_, bytes_);
                base_ = nullptr;
                bytes_ = 0;
            }
            Header& header() const noexcept { return *static_cast<Header*>(base_); }
            Reader& reader(std::size_t i) const noexcept {
                return *reinterpret_cast<Reader*>(static_cast<char*>(base_) + line + i * line);
            }
            Slot& slot(std::size_t i) const noexcept {
                const Header& h = header();
                return *reinterpret_cast<Slot*>(static_cast<char*>(base_) + line + std::size_t(h.readers) * line +
                                                i * (line + std::size_t(h.slot_capacity)));
            }
            std::byte* wire(std::size_t i) const noexcept { return reinterpret_cast<std::byte*>(&slot(i)) + line; }
            explicit operator bool() const noexcept { return base_ != nullptr; }

        private:
            void* base_ = nullptr;
            std::size_t bytes_ = 0;
        };

        inline XResult<Mapping> map(int fd, std::size_t bytes) {
            void* p = ::mmap(nullptr, bytes, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
            if (p == MAP_FAILED) return os_error("mmap", errno);
            return Mapping(p, bytes);
        }

        // Opens an existing region and maps it, after its header matches T.
        template <typename T>
        XResult<Mapping> open_region(std::string_view name) {
            const std::string object = object_name(name);
            const int fd = ::shm_open(object.c_str(), O_RDWR, 0);
            if (fd < 0) return os_error("shm_open", errno);
            struct stat st {};
            if (::fstat(fd, &st) != 0) {
                const int err = errno;
                ::close(fd);
                return os_error("fstat", err);
            }
            const auto size = static_cast<std::uint64_t>(st.st_size);
            if (size < line) {
                ::close(fd);
                return XError{XErrc::truncated, "shared region: shorter than its header (not created yet?)"};
            }
            auto mapped = map(fd, static_cast<std::size_t>(size));
            ::close(fd);
            if (!mapped) return std::move(mapped).error();
            Mapping m = std::move(*mapped);
            const Header& h = m.header();
            if (h.magic.load(std::memory_order_acquire) != magic)
                return XError{XErrc::bad_magic, "shared region: not a publication region (or not initialized yet)"};
            if (h.version != layout_version)
                return XError{XErrc::unsupported_version, "shared region: another layout version"};
            if (h.root_type_id != wire_root_type_id_v<T>())
                return XError{XErrc::root_type_mismatch, "shared region: another root type"};
            if (h.schema_hash != wire_schema_hash_v<T>())
                return XError{XErrc::schema_mismatch, "shared region: another schema"};
            if (h.slots < 3 || h.slot_capacity % line != 0 || region_bytes(h.slots, h.readers, h.slot_capacity) > size)
                return XError{XErrc::size_mismatch, "shared region: its size disagrees with its header"};
            return m;
        }

        // GCC refuses atomic_thread_fence under ThreadSanitizer (-Wtsan).
        // Its TSan builds keep the compiler barrier only: they run on x86,
        // where an acquire or release fence emits no instruction anyway,
        // and the copies' reads are ignored (IgnoreReads below). Clang keeps
        // the fence (its TSan also runs on ARM, which needs it).
        inline void fence(std::memory_order order) noexcept {
#if defined(XBUFFER_SHM_TSAN) && !defined(__clang__)
            std::atomic_signal_fence(order);
#else
            std::atomic_thread_fence(order);
#endif
        }

        // Seqlock copies race with the writer by design (the generation
        // tells a torn copy); ThreadSanitizer is told to ignore those reads.
        struct IgnoreReads {
#if defined(XBUFFER_SHM_TSAN)
            IgnoreReads() noexcept { AnnotateIgnoreReadsBegin(__FILE__, __LINE__); }
            ~IgnoreReads() { AnnotateIgnoreReadsEnd(__FILE__, __LINE__); }
#endif
        };
    } // namespace shm_detail

    struct XShmOptions {
        std::uint32_t slots = 3;           // K, at least 3 (the latest, the next, one for a reader)
        std::uint32_t readers = 64;        // R: reader entries (one per open reader)
        std::uint64_t slot_capacity = 0;   // the largest wire a slot takes (rounded up to 64 bytes)
    };

    // What a publication did.
    struct XShmPublication {
        bool published = false;        // false: skipped, every slot but the latest is leased
        std::uint32_t slot = 0;
        std::uint64_t generation = 0;  // the slot's generation (even) when published
        std::uint64_t bytes = 0;
    };

    template <typename T>
    class XShmPublisher {
    public:
        // Creates the region `name` (refused when it exists: remove() a
        // stale one first) and becomes its writer.
        static XResult<XShmPublisher> create(std::string_view name, XShmOptions options) {
            using namespace shm_detail;
            if (options.slots < 3 || options.slots > 0xFFFF || options.readers > 0xFFFF || options.slot_capacity == 0)
                return XError{XErrc::invalid_argument, "XShmPublisher::create: at least 3 slots, a slot capacity"};
            const std::uint64_t capacity = (options.slot_capacity + line - 1) / line * line;
            const std::uint64_t bytes = region_bytes(options.slots, options.readers, capacity);
            const std::string object = object_name(name);
            const int fd = ::shm_open(object.c_str(), O_RDWR | O_CREAT | O_EXCL, 0600);
            if (fd < 0) return os_error("shm_open", errno);
            if (::ftruncate(fd, static_cast<off_t>(bytes)) != 0) {
                const int err = errno;
                ::close(fd);
                ::shm_unlink(object.c_str());
                return os_error("ftruncate", err);
            }
            auto mapped = map(fd, static_cast<std::size_t>(bytes));
            ::close(fd);
            if (!mapped) {
                ::shm_unlink(object.c_str());
                return std::move(mapped).error();
            }
            Mapping m = std::move(*mapped);
            Header& h = m.header();  // the new object reads as zeros
            h.version = layout_version;
            h.slots = static_cast<std::uint16_t>(options.slots);
            h.readers = static_cast<std::uint16_t>(options.readers);
            h.root_type_id = wire_root_type_id_v<T>();
            h.schema_hash = wire_schema_hash_v<T>();
            h.slot_capacity = capacity;
            h.writer.store(self(), std::memory_order_relaxed);
            h.magic.store(magic, std::memory_order_release);
            return XShmPublisher(std::move(m), std::string(name));
        }

        // Takes over the region `name` as its writer, after a writer that
        // is gone (or closed). Refused while another writer runs.
        static XResult<XShmPublisher> open(std::string_view name) {
            using namespace shm_detail;
            auto mapped = open_region<T>(name);
            if (!mapped) return std::move(mapped).error();
            Mapping m = std::move(*mapped);
            Header& h = m.header();
            std::uint64_t old = h.writer.load(std::memory_order_acquire);
            for (;;) {
                if (old != 0 && !pid_gone(old))
                    return XError{XErrc::invalid_state, "XShmPublisher::open: another writer runs"};
                if (h.writer.compare_exchange_weak(old, self(), std::memory_order_acq_rel)) break;
            }
            return XShmPublisher(std::move(m), std::string(name));
        }

        // Removes the region's name (mapped regions stay until unmapped).
        static XStatus remove(std::string_view name) {
            const std::string object = shm_detail::object_name(name);
            if (::shm_unlink(object.c_str()) != 0 && errno != ENOENT) return shm_detail::os_error("shm_unlink", errno);
            return {};
        }

        XShmPublisher(XShmPublisher&&) noexcept = default;
        XShmPublisher& operator=(XShmPublisher&& o) noexcept {
            if (this != &o) {
                release_writer();
                map_ = std::move(o.map_);
                name_ = std::move(o.name_);
                next_ = o.next_;
                published_ = o.published_;
                skipped_ = o.skipped_;
            }
            return *this;
        }
        ~XShmPublisher() { release_writer(); }

        // Publishes buf's state: its compact wire (save_compact_into) into a
        // free slot, then latest. Skipped (published false) when readers
        // lease every slot but the latest; capacity_exceeded when the wire
        // is larger than a slot.
        XResult<XShmPublication> publish(XBuffer<T>& buf) {
            return publish_with([&buf](std::span<std::byte> out) -> XResult<std::size_t> {
                auto size = buf.try_save_compact_into(std::span<char>(reinterpret_cast<char*>(out.data()), out.size()));
                if (!size) return std::move(size).error();
                if (*size > out.size())
                    return XError{XErrc::capacity_exceeded, "XShmPublisher::publish: the wire is larger than a slot"};
                return *size;
            });
        }

        // The same with a writer of its own: write(std::span<std::byte>)
        // writes a dense wire of T (as save_compact_into) and returns its
        // size, or an error.
        template <class Write>
        XResult<XShmPublication> publish_with(Write&& write) {
            using namespace shm_detail;
            Header& h = map_.header();
            const std::uint32_t k = h.slots;
            for (int round = 0; round < 2; ++round) {
                const std::uint64_t latest = h.latest.load(std::memory_order_relaxed);
                for (std::uint32_t n = 0; n < k; ++n) {
                    const std::uint32_t s = (next_ + n) % k;
                    if (s + 1u == latest) continue;
                    Slot& slot = map_.slot(s);
                    const std::uint64_t old = slot.generation.load(std::memory_order_relaxed);
                    if (leased(old, std::memory_order_relaxed)) continue;
                    const std::uint64_t seq = h.sequence.load(std::memory_order_relaxed) + 1u;
                    h.sequence.store(seq, std::memory_order_relaxed);
                    // Mark it, then look at the leases again: a reader that
                    // leased `old` meanwhile reads it still, and keeps it.
                    slot.generation.store(2u * seq - 1u, std::memory_order_seq_cst);
                    if (leased(old, std::memory_order_seq_cst)) {
                        slot.generation.store(old, std::memory_order_release);
                        continue;
                    }
                    // The odd generation before any byte of the wire: a copy
                    // reader that sees a byte of this write sees it odd after.
                    fence(std::memory_order_release);
                    auto size = write(std::span<std::byte>(map_.wire(s), std::size_t(h.slot_capacity)));
                    if (!size) return std::move(size).error();  // the slot stays odd: never read
                    slot.bytes.store(*size, std::memory_order_relaxed);
                    slot.generation.store(2u * seq, std::memory_order_release);
                    h.latest.store(s + 1u, std::memory_order_release);
                    next_ = (s + 1u) % k;
                    ++published_;
                    return XShmPublication{true, s, 2u * seq, *size};
                }
                // Every slot but the latest is leased: a reader that died
                // may hold one.
                if (round == 0 && reap() == 0) break;
            }
            ++skipped_;
            return XShmPublication{};
        }

        // Clears the entries of readers that no longer run; their count.
        // The lease of a cleared entry stays as it was: only an entry's
        // owner writes its lease (a reader that takes the entry meanwhile
        // may have leased already), and leased() skips free entries.
        std::size_t reap() noexcept {
            using namespace shm_detail;
            std::size_t cleared = 0;
            const Header& h = map_.header();
            for (std::size_t i = 0; i < h.readers; ++i) {
                Reader& r = map_.reader(i);
                std::uint64_t pid = r.pid.load(std::memory_order_acquire);
                if (!pid_gone(pid)) continue;
                if (r.pid.compare_exchange_strong(pid, 0, std::memory_order_acq_rel)) ++cleared;
            }
            return cleared;
        }

        std::uint64_t published() const noexcept { return published_; }
        std::uint64_t skipped() const noexcept { return skipped_; }
        std::uint64_t slot_capacity() const noexcept { return map_.header().slot_capacity; }

    private:
        XShmPublisher(shm_detail::Mapping m, std::string name) noexcept : map_(std::move(m)), name_(std::move(name)) {}

        // A lease counts while its entry has an owner, dead or not (a dead
        // one until reap() clears it). A reader takes its entry before it
        // writes a lease, so the lease seen here comes with its owner's pid.
        bool leased(std::uint64_t generation, std::memory_order order) const noexcept {
            if (generation == 0 || (generation & 1u) != 0) return false;
            const shm_detail::Header& h = map_.header();
            for (std::size_t i = 0; i < h.readers; ++i) {
                const shm_detail::Reader& r = map_.reader(i);
                if (r.lease.load(order) == generation && r.pid.load(std::memory_order_acquire) != 0) return true;
            }
            return false;
        }
        void release_writer() noexcept {
            if (!map_) return;
            std::uint64_t me = shm_detail::self();
            (void)map_.header().writer.compare_exchange_strong(me, 0, std::memory_order_acq_rel);
            map_.reset();
        }

        shm_detail::Mapping map_;
        std::string name_;
        std::uint32_t next_ = 0;
        std::uint64_t published_ = 0;
        std::uint64_t skipped_ = 0;
    };

    template <typename T>
    class XShmReader {
    public:
        // Opens the region `name` and takes a reader entry. Refused when
        // the region's root type or schema differs from T's, and when every
        // entry is taken by a reader that runs.
        static XResult<XShmReader> open(std::string_view name) {
            using namespace shm_detail;
            auto mapped = open_region<T>(name);
            if (!mapped) return std::move(mapped).error();
            Mapping m = std::move(*mapped);
            const std::uint64_t me = self();
            for (int round = 0; round < 2; ++round) {
                for (std::size_t i = 0; i < m.header().readers; ++i) {
                    Reader& r = m.reader(i);
                    std::uint64_t pid = r.pid.load(std::memory_order_relaxed);
                    if (pid != 0 && !(round == 1 && pid_gone(pid))) continue;
                    // The old lease is left alone until the entry is ours
                    // (another reader may take it first); it counts as a
                    // lease until then, which only costs the writer a slot.
                    if (r.pid.compare_exchange_strong(pid, me, std::memory_order_acq_rel)) {
                        r.lease.store(0, std::memory_order_release);
                        return XShmReader(std::move(m), i);
                    }
                }
            }
            return XError{XErrc::capacity_exceeded, "XShmReader::open: every reader entry is taken"};
        }

        XShmReader(XShmReader&& o) noexcept
            : map_(std::move(o.map_)), entry_(o.entry_), rx_(o.rx_), generation_(o.generation_) {}
        XShmReader& operator=(XShmReader&& o) noexcept {
            if (this != &o) {
                close();
                map_ = std::move(o.map_);
                entry_ = o.entry_;
                rx_ = o.rx_;
                generation_ = o.generation_;
            }
            return *this;
        }
        ~XShmReader() { close(); }

        // A lease read: f(const XView<T>&) on the latest publication in
        // place, which the writer leaves alone until f returns. no_root
        // when nothing is published yet.
        template <class F>
        XStatus read(F&& f) {
            using namespace shm_detail;
            Header& h = map_.header();
            Reader& me = map_.reader(entry_);
            for (std::uint32_t tries = 0;; ++tries) {
                if (tries == max_tries) [[unlikely]]
                    return XError{XErrc::invalid_state, "XShmReader::read: the latest slot never held still"};
                const std::uint64_t latest = h.latest.load(std::memory_order_acquire);
                if (latest == 0 || latest > h.slots)
                    return XError{XErrc::no_root, "XShmReader::read: nothing published yet"};
                Slot& slot = map_.slot(latest - 1u);
                const std::uint64_t g = slot.generation.load(std::memory_order_acquire);
                if (g == 0 || (g & 1u) != 0) continue;
                me.lease.store(g, std::memory_order_seq_cst);
                if (slot.generation.load(std::memory_order_seq_cst) != g) {
                    me.lease.store(0, std::memory_order_relaxed);
                    continue;
                }
                const std::uint64_t bytes = slot.bytes.load(std::memory_order_relaxed);
                auto view = rx_.template view<T, XCheck::admit>(
                    std::span<const std::byte>(map_.wire(latest - 1u), std::size_t(bytes < h.slot_capacity ? bytes : h.slot_capacity)));
                if (!view) {
                    me.lease.store(0, std::memory_order_release);
                    return std::move(view).error();
                }
                generation_ = g;
                f(*view);
                me.lease.store(0, std::memory_order_release);
                return {};
            }
        }

        // A copy read without a lease: the latest publication into dst
        // (XReceiver::reload with XCheck::admit), copied again when the
        // writer took the slot meanwhile.
        XStatus copy_into(XBuffer<T>& dst) {
            using namespace shm_detail;
            const Header& h = map_.header();
            for (std::uint32_t tries = 0;; ++tries) {
                if (tries == max_tries) [[unlikely]]
                    return XError{XErrc::invalid_state, "XShmReader::copy_into: every copy was torn"};
                const std::uint64_t latest = h.latest.load(std::memory_order_acquire);
                if (latest == 0 || latest > h.slots)
                    return XError{XErrc::no_root, "XShmReader::copy_into: nothing published yet"};
                Slot& slot = map_.slot(latest - 1u);
                const std::uint64_t g = slot.generation.load(std::memory_order_acquire);
                if (g == 0 || (g & 1u) != 0) continue;
                const std::uint64_t bytes = slot.bytes.load(std::memory_order_relaxed);
                XStatus status;
                {
                    [[maybe_unused]] IgnoreReads ignore;
                    status = rx_.template reload<XCheck::admit>(
                        dst, std::span<const std::byte>(map_.wire(latest - 1u),
                                                        std::size_t(bytes < h.slot_capacity ? bytes : h.slot_capacity)));
                }
                fence(std::memory_order_acquire);
                if (slot.generation.load(std::memory_order_relaxed) != g) continue;  // torn: again
                if (status) generation_ = g;
                return status;
            }
        }

        // The generation of the last read (publication generation / 2).
        std::uint64_t generation() const noexcept { return generation_; }
        // The reader entry this reader holds.
        std::size_t entry() const noexcept { return entry_; }

    private:
        // Tries before a read gives up (a writer that publishes faster than
        // a copy, or a region another program corrupted).
        static constexpr std::uint32_t max_tries = 1u << 20;

        XShmReader(shm_detail::Mapping m, std::size_t entry) noexcept
            : map_(std::move(m)), entry_(entry), rx_(maximum_capacity(std::size_t(map_.header().slot_capacity))) {}

        void close() noexcept {
            if (!map_) return;
            shm_detail::Reader& r = map_.reader(entry_);
            r.lease.store(0, std::memory_order_release);
            std::uint64_t me = shm_detail::self();
            (void)r.pid.compare_exchange_strong(me, 0, std::memory_order_acq_rel);
            map_.reset();
        }

        shm_detail::Mapping map_;
        std::size_t entry_ = 0;
        XReceiver<XLink::server_peer> rx_;
        std::uint64_t generation_ = 0;
    };
} // namespace xbuffer

#endif // XBUFFER_SHM_PUBLISH
