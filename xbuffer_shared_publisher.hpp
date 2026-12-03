#ifndef XBUFFER_SHARED_PUBLISHER_HPP
#define XBUFFER_SHARED_PUBLISHER_HPP

// The server side of shared deltas: XSyncPublisher (the tick and its body
// store), XSyncDirtyTable and XSyncImageTable, per-connection state
// (XSyncConn hot, XSyncConnCold cold) and XSyncMessage (one message for one
// connection). Each entity's body is written once per tick and copied into
// every message that carries it; a keyed table sends each client the slot the
// server gave it for the entity. Usage and the four contracts (checked under
// XBUFFER_SYNC_CHECKS): docs/SHARED_DELTA.md. Clients do not need this
// header. A publisher and its tables are used from one thread.

#include "xbuffer_shared_delta.hpp"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <iterator>
#include <limits>
#include <span>
#include <type_traits>
#include <utility>
#include <vector>


namespace xbuffer::xsync {

    /// A tick no entry has seen.
    inline constexpr std::uint32_t kSyncNever = 0xFFFFFFFFu;

    template <class Conn> class XSyncMessage;
    template <unsigned K, class T, std::size_t ChangeOp, std::size_t EnterOp> class XSyncDirtyTable;
    template <unsigned K, class T, std::size_t ChangeOp, std::size_t EnterOp> class XSyncTrackedDirtyTable;
    template <unsigned K, class T, class Index, bool Keyed, std::size_t Align> class XSyncImageTable;

    namespace sd_detail {
        [[noreturn]] XBUFFER_DETAIL_COLD inline void sync_fail(const char* what) {
            XBUFFER_THROW(XException(XErrc::invalid_state, what));
        }
        [[noreturn]] XBUFFER_DETAIL_COLD inline void sync_too_many() {
            XBUFFER_THROW(std::length_error("xsync: more than 2^24 - 1 ops in one section"));
        }
        // An entity's two bodies of this tick in the publisher's store: a
        // change body (tick, off, len) and an enter body (ktick, koff, klen).
        // A body counts only when its tick is the publisher's.
        struct EntryHead {
            std::uint32_t tick = kSyncNever, ktick = kSyncNever;
            std::uint32_t off = 0, len = 0, koff = 0, klen = 0;
        };
        constexpr std::uint32_t section(std::size_t n, unsigned table, XSyncKind kind) noexcept {
            return std::uint32_t(n) << 8 | std::uint32_t(table << 2 | unsigned(kind));
        }
        // How the slow paths take the application's Src: a light view by value
        // when it fits in registers on the platform ABI (2 pointers on SysV/ARM64,
        // 1 pointer on Windows x64 MSVC), otherwise by reference to avoid stack
        // copies and callee-saved XMM spills in hot dispatchers.
        template <class S, class B = std::remove_cvref_t<S>>
#if defined(_WIN64) && defined(_MSC_VER) && !defined(__clang__)
        using src_arg = std::conditional_t<std::is_trivially_copyable_v<B> && sizeof(B) <= sizeof(void*), B, std::remove_reference_t<S>&>;
#else
        using src_arg = std::conditional_t<std::is_trivially_copyable_v<B> && sizeof(B) <= 2 * sizeof(void*), B, std::remove_reference_t<S>&>;
#endif
        // A message's bytes up to q kept and n more writable past them:
        // returns where q is now (end is out.data() + out.capacity()).
        // Returning a single pointer avoids a 16-byte hidden-return stack temp on Win64.
        XBUFFER_DETAIL_COLD inline char* grow_message(XSyncOut& out, char* q, std::size_t n) {
            out.commit(std::size_t(q - out.data()) - out.size());
            return out.tail(n);
        }
        // Small compile-time-indexed uint32_t storage without an array member for N <= 4,
        // so MSVC can SROA XSyncMessage and does not emit /GS stack cookies for it.
        template <std::size_t N> struct SmallU32 {
            std::array<std::uint32_t, N> v{};
            template <std::size_t J> XBUFFER_DETAIL_INLINE std::uint32_t& at() noexcept { return v[J]; }
            template <std::size_t J> XBUFFER_DETAIL_INLINE std::uint32_t at() const noexcept { return v[J]; }
        };
        template <> struct SmallU32<1> {
            std::uint32_t v0 = 0;
            template <std::size_t J> XBUFFER_DETAIL_INLINE std::uint32_t& at() noexcept { static_assert(J == 0); return v0; }
            template <std::size_t J> XBUFFER_DETAIL_INLINE std::uint32_t at() const noexcept { static_assert(J == 0); return v0; }
        };
        template <> struct SmallU32<2> {
            std::uint32_t v0 = 0, v1 = 0;
            template <std::size_t J> XBUFFER_DETAIL_INLINE std::uint32_t& at() noexcept {
                if constexpr (J == 0) return v0; else { static_assert(J == 1); return v1; }
            }
            template <std::size_t J> XBUFFER_DETAIL_INLINE std::uint32_t at() const noexcept {
                if constexpr (J == 0) return v0; else { static_assert(J == 1); return v1; }
            }
        };
        template <> struct SmallU32<3> {
            std::uint32_t v0 = 0, v1 = 0, v2 = 0;
            template <std::size_t J> XBUFFER_DETAIL_INLINE std::uint32_t& at() noexcept {
                if constexpr (J == 0) return v0; else if constexpr (J == 1) return v1; else { static_assert(J == 2); return v2; }
            }
            template <std::size_t J> XBUFFER_DETAIL_INLINE std::uint32_t at() const noexcept {
                if constexpr (J == 0) return v0; else if constexpr (J == 1) return v1; else { static_assert(J == 2); return v2; }
            }
        };
        template <> struct SmallU32<4> {
            std::uint32_t v0 = 0, v1 = 0, v2 = 0, v3 = 0;
            template <std::size_t J> XBUFFER_DETAIL_INLINE std::uint32_t& at() noexcept {
                if constexpr (J == 0) return v0; else if constexpr (J == 1) return v1; else if constexpr (J == 2) return v2; else { static_assert(J == 3); return v3; }
            }
            template <std::size_t J> XBUFFER_DETAIL_INLINE std::uint32_t at() const noexcept {
                if constexpr (J == 0) return v0; else if constexpr (J == 1) return v1; else if constexpr (J == 2) return v2; else { static_assert(J == 3); return v3; }
            }
        };
        template <class... F> constexpr std::size_t conn_bytes() noexcept {
            return 4 + 6 * sizeof...(F) + (std::size_t(0) + ... + F::hot);
        }
    } // namespace sd_detail

    // ---- publisher -----------------------------------------------------------------

    /// The tick (32 bits, strictly increasing; not kSyncNever) and the store of
    /// this tick's bodies. Entries record where their bodies are by offset, so
    /// the store may grow while a tick is being dispatched.
    class XSyncPublisher {
    public:
        /// Starts a tick: the store empties and tables may publish again.
        void begin_tick(std::uint32_t tick) {
            if (phase_ == Phase::publishing || phase_ == Phase::interrupted) [[unlikely]]
                sd_detail::sync_fail("xsync: finish the interrupted publication before starting a tick");
            if (tick == kSyncNever || (tick_ != kSyncNever && tick <= tick_)) [[unlikely]]
                sd_detail::sync_fail("xsync: begin_tick needs a tick past the last one (and not 0xFFFFFFFF)");
            tick_ = tick;
            bodies_.clear();
            phase_ = Phase::ready;
        }
        std::uint32_t tick() const noexcept { return tick_; }
        /// Whether a message of this tick has been started (no publish after that).
        bool dispatching() const noexcept { return phase_ == Phase::dispatching; }
        /// Experimental: whether a table's publication is interrupted: its
        /// publish threw while reading the source or writing a body, and that
        /// table's publish is retried or its publication abandoned before
        /// anything else of the tick. false after a publish that threw while
        /// its range was being copied: the table took nothing of it, the
        /// source is unread and the publisher is ready; pass the range again,
        /// in this tick or a later one. It describes the publication, not the
        /// range of the call that threw: a retry that threw may not have
        /// taken its range (see the dirty tables' publish).
        bool interrupted() const noexcept { return phase_ == Phase::interrupted; }
        const XSyncOut& bodies() const noexcept { return bodies_; }
        std::size_t bytes() const noexcept { return bodies_.capacity(); }
        void reserve(std::size_t n) { bodies_.reserve(n); }

    private:
        template <class> friend class XSyncMessage;
        template <unsigned, class, std::size_t, std::size_t> friend class XSyncDirtyTable;
        template <unsigned, class, class, bool, std::size_t> friend class XSyncImageTable;
        template <unsigned, class, std::size_t, std::size_t> friend class XSyncTrackedDirtyTable;
        enum class Phase : std::uint8_t { no_tick, publishing, interrupted, ready, dispatching };
        XBUFFER_DETAIL_INLINE void require_message() const {
            if (phase_ < Phase::ready) [[unlikely]] {
                if (phase_ == Phase::no_tick) sd_detail::sync_fail("xsync: call begin_tick before publishing");
                sd_detail::sync_fail("xsync: finish publishing before starting a message");
            }
        }
        // A source read or body allocation can throw halfway through publish.
        // The same table may retry. An incomplete snapshot cannot be dispatched.
        class Publication {
        public:
            Publication(XSyncPublisher& pub, std::vector<std::uint32_t>& batch) : pub_(pub), batch_(batch) {
                if (pub.phase_ == Phase::no_tick) [[unlikely]] sd_detail::sync_fail("xsync: call begin_tick before publishing");
                if (pub.phase_ == Phase::dispatching) [[unlikely]] sd_detail::sync_fail("xsync: publish after the tick's first message");
                // A retained nonempty batch keeps its allocation, including
                // when the caller moves the table between attempts.
                const auto* retained = batch.empty() ? nullptr : batch.data();
                if (pub.phase_ == Phase::publishing || pub.pending_batch_ != retained) [[unlikely]]
                    sd_detail::sync_fail("xsync: finish the current table's publication first");
                pub.phase_ = Phase::publishing;
            }
            Publication(const Publication&) = delete;
            ~Publication() {
                if (pub_.pending_batch_) pub_.phase_ = Phase::interrupted;
                else {
                    batch_.clear();  // staging may have thrown before any source masks were read
                    pub_.phase_ = Phase::ready;
                }
            }
        private:
            XSyncPublisher& pub_;
            std::vector<std::uint32_t>& batch_;
        };
        XSyncOut bodies_;
        const std::uint32_t* pending_batch_ = nullptr;
        std::uint32_t tick_ = kSyncNever;
        Phase phase_ = Phase::no_tick;
    };

    // ---- connections ---------------------------------------------------------------

    /// The free slots of table K (with enters and leaves) in a connection's hot
    /// part: a stack of Hot one-byte slots, the last freed taken first. Slots
    /// that do not fit (the stack full, or a slot past 255) go to the cold
    /// part's spill list; taking a slot never fails. Hot is tuning, not a limit.
    template <unsigned K, std::size_t Hot> struct XSyncFreeSlots {
        static_assert(K >= 1 && K < kSyncTables, "xsync: tables 1 to 63");
        static_assert(Hot >= 1 && Hot <= 255, "xsync: a hot stack has 1 to 255 slots");
        static constexpr unsigned table = K;
        static constexpr std::size_t hot = Hot;
    };

    template <class... F> struct XSyncConnCold;

    /// A connection's hot part: the message version and, for each table with
    /// enters and leaves, its free-slot stack. Messages touch it in three
    /// places: a prefetch at construction, enters (slots taken) and finish()
    /// (slots given back, version). Aligned to its size (64 or 128 bytes).
    template <class... F>
    struct alignas(sd_detail::conn_bytes<F...>() <= 64 ? 64 : 128) XSyncConn {
        static constexpr std::size_t keyed = sizeof...(F);
        using cold_type = XSyncConnCold<F...>;
        static constexpr std::array<unsigned, keyed> table{F::table...};
        static constexpr std::array<std::size_t, keyed> hot{F::hot...};
        static constexpr std::array<std::size_t, keyed> at = [] {
            std::array<std::size_t, keyed> a{};
            std::size_t s = 0;
            for (std::size_t j = 0; j < keyed; ++j) { a[j] = s; s += hot[j]; }
            return a;
        }();
        /// Which stack table K uses.
        template <unsigned K> static constexpr std::size_t index = [] {
            for (std::size_t j = 0; j < keyed; ++j) if (table[j] == K) return j;
            return keyed;
        }();

        std::uint32_t version = 0;
        std::array<std::uint32_t, keyed> used{};   // slots given out so far
        std::array<std::uint8_t, keyed> n{};       // free slots on each stack
        std::array<std::uint8_t, keyed> spill{};   // the cold spill list is not empty
        std::array<std::uint8_t, (std::size_t(0) + ... + F::hot)> stack{};   // stack j at at[j], hot[j] places

        /// Fetches c's lines (writing). Safe for any address, one past the end
        /// of an array of connections included: call it after finish() for the
        /// connection served next.
        XBUFFER_DETAIL_INLINE static void prefetch(const XSyncConn* c) noexcept {
            const char* const p = reinterpret_cast<const char*>(c);
            [p]<std::size_t... I>(std::index_sequence<I...>) XBUFFER_DETAIL_LAMBDA_INLINE {
                (XBUFFER_DETAIL_PREFETCH_WITH_MSVC(p + I * 64, 1), ...);
            }(std::make_index_sequence<(sizeof(XSyncConn) + 63) / 64>{});
        }
    };

    /// A fixed-table or root-only subscription needs only its message version.
    template <> struct XSyncConn<> {
        static constexpr std::size_t keyed = 0;
        template <unsigned> static constexpr std::size_t index = keyed;
        using cold_type = XSyncConnCold<>;
        std::uint32_t version = 0;

        XBUFFER_DETAIL_INLINE static void prefetch(const XSyncConn* c) noexcept {
            XBUFFER_DETAIL_PREFETCH_WITH_MSVC(c, 1);
        }
    };

    /// A connection's cold part: the stream (key messages only) and the spill
    /// lists; with XBUFFER_SYNC_CHECKS, which entry holds each slot.
    template <class... F> struct XSyncConnCold {
        std::uint64_t stream = 0;
        std::array<std::vector<std::int32_t>, sizeof...(F)> spill;
#if XBUFFER_SYNC_CHECKS
        std::array<std::vector<std::uint64_t>, sizeof...(F)> owner;   // slot -> entry + 1, 0 when free
        struct SlotMark {
            std::uint32_t message = 0;           // the last message naming this slot
            std::uint32_t covered = kSyncNever;  // the tick of its enter or last delivered change
        };
        std::array<std::vector<SlotMark>, sizeof...(F)> mark;
        std::uint32_t serial = 0;
#endif
        std::size_t bytes() const noexcept {
            std::size_t n = 0;
            for (const auto& v : spill) n += v.capacity() * sizeof(std::int32_t);
            return n;
        }
    };

    template <> struct XSyncConnCold<> {
        std::uint64_t stream = 0;
        std::size_t bytes() const noexcept { return 0; }
    };

    // ---- message ---------------------------------------------------------------------

    /// One message for one connection, built in out: the head and the root
    /// record at construction, the tables' sections, then finish(). Its
    /// members are forced inline and its address never leaves the caller, so
    /// its cursor stays in registers.
    template <class Conn>
    class XSyncMessage {
    public:
        using conn_type = Conn;
        using cold_type = typename Conn::cold_type;

        /// A delta: the connection's next version.
        template <class Root>
        XBUFFER_DETAIL_INLINE XSyncMessage(XSyncPublisher& pub, Conn& conn, cold_type& cold, XSyncOut& out, const Root& root)
            : pub_(&pub), conn_(&conn), cold_(&cold), out_(&out) {
            pub.require_message();
            Conn::prefetch(&conn);
            start(root, 0, nullptr);
        }
        /// A key message of stream: the connection starts over (version 1,
        /// every slot free). Release the units it held first (contract 3).
        template <class Root>
        XSyncMessage(XSyncPublisher& pub, Conn& conn, cold_type& cold, XSyncOut& out, const Root& root, std::uint64_t stream)
            : pub_(&pub), conn_(&conn), cold_(&cold), out_(&out) {
            pub.require_message();
            conn = Conn{};
            if constexpr (Conn::keyed != 0) {
                for (auto& v : cold.spill) v.clear();
#if XBUFFER_SYNC_CHECKS
                for (auto& v : cold.owner) v.clear();
                for (auto& v : cold.mark) v.clear();
#endif
            }
            cold.stream = stream;
            start(root, kFlagKey, &stream);
        }
        XSyncMessage(const XSyncMessage&) = delete;
        XSyncMessage& operator=(const XSyncMessage&) = delete;

        /// Ends the message: the slots that left are free from the next
        /// message on, the version goes up and is written. Returns the length.
        XBUFFER_DETAIL_INLINE std::size_t finish() {
#if XBUFFER_SYNC_CHECKS
            check_tick();
#endif
            XSyncOut& o = *out_;
            char* const b = o.data();
            Conn& c = *conn_;
            [&]<std::size_t... J>(std::index_sequence<J...>) XBUFFER_DETAIL_LAMBDA_INLINE {
                (give<J>(c, b), ...);
            }(std::make_index_sequence<Conn::keyed>{});
            const std::uint32_t ver = c.version + 1;
            c.version = ver;
            sd_detail::store<std::uint32_t>(b + 4, ver);
            const std::size_t n = std::size_t(q_ - b);
            o.commit(n - o.size());
            return n;
        }

    private:
        template <unsigned, class, std::size_t, std::size_t> friend class XSyncDirtyTable;
        template <unsigned, class, class, bool, std::size_t> friend class XSyncImageTable;

        template <class Root>
        XBUFFER_DETAIL_INLINE void start(const Root& root, std::uint8_t flags, const std::uint64_t* stream) {
            static_assert(XRecordBody<Root>::container_count == 0, "xsync: the root record (table 0) has no containers");
            pub_->phase_ = XSyncPublisher::Phase::dispatching;
            XSyncOut& o = *out_;
            o.clear();
            constexpr std::size_t need = kSyncHead + 8 + XRecordBody<Root>::whole_body::fixed + kSyncSlack;
            if (o.capacity() < need) [[unlikely]] o.reserve(need);
            char* const b = o.data();
            b[0] = 'X'; b[1] = 'S'; b[2] = char(kFormat); b[3] = char(flags);
            char* d = b + kSyncHead;
            if (stream) { sd_detail::store<std::uint64_t>(d, *stream); d += 8; }
            q_ = XRecordBody<Root>::put_whole(d, root);
            end_ = b + o.capacity();
#if XBUFFER_SYNC_CHECKS
            tick_ = pub_->tick_;
            if constexpr (Conn::keyed != 0) {
                if (++cold_->serial == 0) [[unlikely]] {
                    for (auto& table : cold_->mark) for (auto& slot : table) slot.message = 0;
                    cold_->serial = 1;
                }
                serial_ = cold_->serial;
            }
#endif
        }
        // Room for n more bytes at q_.
        XBUFFER_DETAIL_INLINE void room(std::size_t n) {
            if (std::size_t(end_ - q_) < n) [[unlikely]] {
                q_ = sd_detail::grow_message(*out_, q_, n);
                end_ = out_->data() + out_->capacity();
            }
        }
        // The same inside a section: its cursor q and its head sec move with the bytes.
        XBUFFER_DETAIL_INLINE void room(char*& q, char*& sec, std::size_t n) {
            if (std::size_t(end_ - q) < n) [[unlikely]] {
                const std::ptrdiff_t off = q - sec;
                q = sd_detail::grow_message(*out_, q, n);
                sec = q - off;
                end_ = out_->data() + out_->capacity();
            }
        }
        XBUFFER_DETAIL_INLINE static void count(std::size_t n) {
            if (n > kSyncSectionMax) [[unlikely]] sd_detail::sync_too_many();
        }
        XBUFFER_DETAIL_INLINE const char* bodies() const noexcept { return pub_->bodies_.data(); }

        // Taking slots of stack J: the counters in locals while a section
        // writes (its stores may alias the connection), written back by done().
        template <std::size_t J> struct Taker {
            Conn& c;
            cold_type& k;
            std::uint32_t n, used;
            XBUFFER_DETAIL_INLINE Taker(Conn& conn, cold_type& cold) noexcept : c(conn), k(cold), n(conn.n[J]), used(conn.used[J]) {}
            XBUFFER_DETAIL_INLINE std::uint32_t take() {
                if (n) return c.stack[Conn::at[J] + --n];
                if (c.spill[J]) [[unlikely]] return unspill<J>(c, k);
                return used++;
            }
            XBUFFER_DETAIL_INLINE void done() noexcept { c.n[J] = std::uint8_t(n); c.used[J] = used; }
        };
        template <std::size_t J> XBUFFER_DETAIL_COLD static std::uint32_t unspill(Conn& c, cold_type& k) noexcept {
            auto& sp = k.spill[J];
            const std::int32_t v = sp.back();
            sp.pop_back();
            c.spill[J] = std::uint8_t(!sp.empty());
            return std::uint32_t(v);
        }
        // Gives back the k slots of stack J at p (u32 each, the leave
        // section's ops), one by one: what does not fit the stack spills.
        template <std::size_t J> XBUFFER_DETAIL_COLD static void give_slow(Conn& c, cold_type& cold, const char* p, std::size_t k) {
            std::uint32_t n = c.n[J];
            for (std::size_t i = 0; i < k; ++i) {
                const std::uint32_t v = sd_detail::load<std::uint32_t>(p + 4 * i);
                if (n < Conn::hot[J] && v < 256) c.stack[Conn::at[J] + n++] = std::uint8_t(v);
                else { cold.spill[J].push_back(std::int32_t(v)); c.spill[J] = 1; }
            }
            c.n[J] = std::uint8_t(n);
        }
        template <std::size_t J> XBUFFER_DETAIL_INLINE void give(Conn& c, const char* base) {
            const std::uint32_t k = ln_.template at<J>();
            if (!k) return;
            const char* const p = base + loff_.template at<J>();
#if XBUFFER_SYNC_CHECKS
            for (std::uint32_t i = 0; i < k; ++i) cold_->owner[J][sd_detail::load<std::uint32_t>(p + 4 * i)] = 0;
#endif
            const std::uint32_t n = c.n[J];
            // In size_t: a 32-bit n + k could wrap, and the compiler then
            // cannot prove that the loop stays inside stack J.
            if (std::size_t(n) + k <= Conn::hot[J] && c.used[J] <= 256) [[likely]] {
                std::uint8_t* dst = c.stack.data() + Conn::at[J] + n;
                std::size_t i = 0;
                XBUFFER_DETAIL_NOVECTOR
                do {
                    dst[i] = std::uint8_t(sd_detail::load<std::uint32_t>(p + 4 * i));
                } while (++i < k);
                c.n[J] = std::uint8_t(n + k);
            } else give_slow<J>(c, *cold_, p, k);
        }

#if XBUFFER_SYNC_CHECKS
        void check_tick() const {
            if (tick_ != pub_->tick_) sd_detail::sync_fail("xsync: a message used across ticks");
        }
        // Slot s of stack J named in this message: not twice, and held by
        // entry + 1 (want 0: any holder).
        template <std::size_t J> void check_slot(std::uint32_t s, std::uint64_t want) {
            auto& own = cold_->owner[J];
            auto& mk = cold_->mark[J];
            if (s >= own.size() || own[s] == 0) sd_detail::sync_fail("xsync: a slot the connection does not hold");
            if (want && own[s] != want) sd_detail::sync_fail("xsync: a slot held by another entry (the slot enters() gave is not the one passed)");
            if (mk[s].message == serial_) sd_detail::sync_fail("xsync: a slot twice in one message");
            mk[s].message = serial_;
        }
        template <std::size_t J> void check_take(std::uint32_t s, std::uint32_t entry) {
            auto& own = cold_->owner[J];
            auto& mk = cold_->mark[J];
            if (s >= own.size()) {
                const auto size = std::size_t(s) + 1;
                mk.resize(size);
                own.resize(size, 0);
            }
            if (own[s] != 0) sd_detail::sync_fail("xsync: a slot given out twice (a slot left twice?)");
            if (mk[s].message == serial_) sd_detail::sync_fail("xsync: a slot left and entered in one message");
            own[s] = std::uint64_t(entry) + 1;
            mk[s] = {serial_, tick_};
        }
#endif

        XSyncPublisher* pub_;
        Conn* conn_;
        cold_type* cold_;
        XSyncOut* out_;
        char* q_;
        char* end_;
        sd_detail::SmallU32<Conn::keyed> loff_{};   // each stack's leave ops, from the message's start
        sd_detail::SmallU32<Conn::keyed> ln_{};     // and how many
#if XBUFFER_SYNC_CHECKS
        std::uint32_t tick_ = kSyncNever, serial_ = 0;
#endif
    };

    // ---- dirty table -----------------------------------------------------------------

    namespace sd_detail {
        struct PublishedIndices {
            std::vector<std::uint32_t> ids;
            std::uint32_t tick = kSyncNever;

            // Reserve before consuming dirty flags. Each distinct held entity can
            // append at most once, including across retries and multiple batches.
            void prepare(std::uint32_t next, std::size_t batch, std::size_t entities) {
                if (tick != next) { ids.clear(); tick = next; }
                const auto needed = ids.size() + std::min(batch, entities - ids.size());
                if (needed > ids.capacity())
                    ids.reserve(std::max(needed, std::min(entities, ids.capacity() * 2)));
            }
        };
    }

    /// Entities with enters and leaves whose changes the application marks
    /// member by member (a dirty bit per member of T, declaration order). The
    /// images (what every holder has) are the application's: Src gives them.
    /// An entry per index (dense): two bodies, the dirty bits not yet used,
    /// and the number of connections holding the entity.
    ///
    /// Src:
    ///   std::uint64_t dirty(std::uint32_t i);              this tick's dirty bits of entity i
    ///   T& image(std::uint32_t i);                         its image
    ///   void load(std::uint32_t i, T& image, std::uint64_t mask);   copies the members in mask in
    ///   (optional) T* images();                            the images as one array (publish prefetches them)
    ///
    /// ChangeOp tunes the inline change-body copy. EnterOp is the room an
    /// enter section reserves per op before it falls back to growth.
    ///
    /// State per entity and tick: the first use (publish, for entities held;
    /// else the tick's first enter) takes the dirty bits.
    /// Bits of earlier ticks that no first use took mean nobody held the
    /// entity then: the image catches up and no body is written. Otherwise
    /// the members in this tick's bits are loaded and their change body is
    /// written once for every holder.
    template <unsigned K, class T, std::size_t ChangeOp = 256, std::size_t EnterOp = 1024>
    class XSyncDirtyTable {
        template <unsigned, class, std::size_t, std::size_t> friend class XSyncTrackedDirtyTable;
        static_assert(K >= 1 && K < kSyncTables, "xsync: tables 1 to 63");
        static_assert(XRecordBody<T>::mask_bits <= 64, "xsync: a dirty bit per member, at most 64");

    public:
        struct Entry {
            // Hot group 1 (changes): 16 bytes contiguous to minimize cache-line splits.
            std::uint32_t tick = kSyncNever, off = 0, len = 0, rtick = kSyncNever;
            // Hot group 2 (enters / leaves): 16 bytes contiguous.
            std::uint32_t ktick = kSyncNever, koff = 0, klen = 0;
            std::int32_t hold = 0;                   // connections holding the entity
            // Cold group (publish / fill only).
            std::uint64_t now = 0, old = 0;          // bits of tick ptick; bits of earlier ticks no first use took
            std::uint32_t ptick = kSyncNever;        // the tick of now (its bits taken from the source)
            // kOwed: an abandoned publication left now and old owed to the
            // holders; kLast: the entity's own work threw, so the next publish
            // does it last; kThrew: it threw on an attempt of this batch
            // (kListing, kListed: abandon_publication is listing it).
            std::uint8_t owed = 0;
#if XBUFFER_SYNC_CHECKS
            // h0 excludes identified departures before delivery. A slot is counted once in sent.
            // left is the number of releases for which the caller supplied only the entity ID.
            std::uint32_t h0 = 0, left = 0, sent = 0;
#endif
        };
        static constexpr std::size_t entry_size = sizeof(Entry);
#if !XBUFFER_SYNC_CHECKS
        // The owed mark sits in the padding after ptick.
        static_assert(sizeof(void*) != 8 || entry_size == 56, "xsync: the dirty table's entry grew");
#endif
        static constexpr unsigned table = K;

        /// n entries, all new (nobody holds anything). Entities carried by an
        /// abandoned publication are dropped with the rest.
        void resize(std::size_t n) {
            if (!pending_.empty()) sd_detail::sync_fail("xsync: finish publishing before resizing the dirty table");
            e_.assign(n, Entry{});
            carried_.clear();
            carried_lone_ = 0;
            change_tick_ = kSyncNever;
        }
        std::size_t size() const noexcept { return e_.size(); }
        std::size_t bytes() const noexcept {
            return e_.capacity() * sizeof(Entry) + (pending_.capacity() + carried_.capacity()) * sizeof(std::uint32_t);
        }
        std::int32_t holders(std::uint32_t i) const noexcept { return e_[i].hold; }

        /// Once per tick, before its first message (contract 1): the dirty
        /// bits of every index in changed are taken, and every changed entity
        /// some connection holds is loaded and encoded (once, for all of them).
        /// Three passes, so the misses of different entities overlap. If it
        /// throws, pub.interrupted() tells the two cases apart. true: a
        /// source read or a body allocation threw; call publish again (the
        /// pending indices go first) or abandon_publication(pub). false: the
        /// copy of the range threw (std::bad_alloc, or the range's own
        /// iteration); the table took nothing of it, the source is unread,
        /// the publisher is ready, and the range is passed again, in this
        /// tick or a later one. A call made with no publication pending took
        /// its range when it returns, or throws with pub.interrupted() true.
        /// A retry took its range when it returns; after a retry that threw
        /// it is not known (the pending indices go first, and a throw there
        /// leaves the range untaken), so the range is passed again with the
        /// table's next call: the next retry, or after abandon_publication the
        /// next publish (the carried list does not hold it). Keep a range
        /// until publish returns; passing it again is always allowed.
        template <class Range, class Src> void publish(XSyncPublisher& pub, const Range& changed, Src&& src) {
            publish_batch(pub, changed, src, nullptr);
        }

        /// After this table's publish threw (a source read or a body
        /// allocation: pub.interrupted() is true) and is not to be retried
        /// this tick: entities an earlier attempt captured keep their bodies
        /// and go out this tick as usual;
        /// every other entity of the batch is carried, its taken dirty bits
        /// owed to the connections that hold it, and the table's next publish
        /// sends it without the caller listing it again. That publish takes
        /// first the carried entities whose own work did not throw, then its
        /// range, then, one by one with their dirty read and body, the
        /// entities whose own work threw (an entity in both is done once), so
        /// an entity that keeps failing delays no other. A carried entity
        /// leaves the list once its dirty bits are taken and nobody holds it.
        /// The publisher is ready again: this tick's messages, begin_tick and
        /// other tables work. Returns the carried indices for logging, the
        /// entity whose work threw last; valid until this table's next
        /// publish or resize. After a publish that threw while copying its
        /// range (pub.interrupted() is false) there is nothing to abandon:
        /// invalid_state.
        std::span<const std::uint32_t> abandon_publication(XSyncPublisher& pub) {
            if (pub.phase_ != XSyncPublisher::Phase::interrupted || pending_.empty() || pub.pending_batch_ != pending_.data())
                sd_detail::sync_fail("xsync: abandon_publication needs this table's interrupted publication");
            carried_.clear();
            carried_.reserve(pending_.size());   // may throw: then nothing changed
            const std::uint32_t tick = pub.tick_;
            Entry* const es = e_.data();
            const std::size_t n = pending_.size(), head = n - lone_;
            // Carried: not captured, and held or with its dirty bits still in
            // the source; the entity that threw last in any case.
            for (const auto i : pending_) {
                Entry& e = es[std::size_t(i)];
                if (e.rtick != tick && (e.hold > 0 || e.ptick != tick || i == threw_)) e.owed |= kListing;
            }
            // In batch order, once each: those whose work did not throw, then
            // those whose work threw on an earlier attempt or publication, then
            // the one that threw last.
            const auto list = [&](std::uint32_t i, std::uint8_t mark) {
                carried_.push_back(i);
                es[std::size_t(i)].owed = std::uint8_t(kOwed | kListed | mark);
            };
            for (std::size_t k = 0; k < head; ++k)
                if ((es[std::size_t(pending_[k])].owed & (kListing | kThrew)) == kListing && pending_[k] != threw_) list(pending_[k], 0);
            const std::size_t first = carried_.size();
            for (std::size_t k = 0; k < head; ++k)   // threw on an earlier attempt
                if ((es[std::size_t(pending_[k])].owed & (kListing | kThrew)) == (kListing | kThrew) && pending_[k] != threw_)
                    list(pending_[k], kLast);
            for (std::size_t k = head; k < n; ++k)
                if ((es[std::size_t(pending_[k])].owed & kListing) && pending_[k] != threw_) list(pending_[k], kLast);
            if (threw_ != kNoEntity && (es[threw_].owed & kListing)) list(threw_, kLast);
            carried_lone_ = carried_.size() - first;
            for (std::size_t k = head; k < n; ++k)   // done, or left the list: no longer last
                if (Entry& e = es[std::size_t(pending_[k])]; !(e.owed & kListed)) e.owed &= std::uint8_t(~kLast);
            for (const auto i : pending_) es[std::size_t(i)].owed &= std::uint8_t(~(kListing | kListed | kThrew));
            pending_.clear();
            lone_ = 0;
            threw_ = kNoEntity;
            pub.pending_batch_ = nullptr;
            pub.phase_ = XSyncPublisher::Phase::ready;
            return carried_;
        }

        /// A leave section: the slots the client keeps the entities at index
        /// in (one per index); each entity has one holder fewer. The slots are
        /// free from the next message on.
        template <class Msg>
        XBUFFER_DETAIL_INLINE void leaves(Msg& m, std::span<const std::int32_t> index, std::span<const std::int32_t> slot) {
            constexpr std::size_t J = Msg::conn_type::template index<K>;
            static_assert(J < Msg::conn_type::keyed, "xsync: the connection has no free slots for this table");
            const std::size_t n = slot.size();
            if (!n) return;
            Msg::count(n);
#if XBUFFER_SYNC_CHECKS
            m.check_tick();
            if (index.size() != n) sd_detail::sync_fail("xsync: leaves() takes an index per slot");
            if (m.ln_.template at<J>()) sd_detail::sync_fail("xsync: two leave sections of one table in a message");
            for (std::size_t i = 0; i < n; ++i) {
                Entry& e = e_[std::size_t(index[i])];
                m.template check_slot<J>(std::uint32_t(slot[i]), std::uint32_t(index[i]) + 1);
                if (e.hold <= 0) sd_detail::sync_fail("xsync: leave of an entity nobody holds");
            }
#endif
            const std::int32_t* const ix = index.data();
            Entry* const es = e_.data();
            {
                std::size_t i = 0;
                XBUFFER_DETAIL_NOVECTOR
                do { XBUFFER_DETAIL_PREFETCH_WITH_MSVC(&es[std::size_t(ix[i])].hold, 1); } while (++i < n);
            }
            m.room(4 + 4 * n);
            char* const q = m.q_;
            sd_detail::store<std::uint32_t>(q, sd_detail::section(n, K, XSyncKind::leave));
            const std::int32_t* const s = slot.data();
            {
                std::size_t i = 0;
                XBUFFER_DETAIL_NOVECTOR
                do { sd_detail::store<std::uint32_t>(q + 4 + 4 * i, std::uint32_t(s[i])); } while (++i < n);
            }
            m.loff_.template at<J>() = std::uint32_t(q + 4 - m.out_->data());
            m.ln_.template at<J>() = std::uint32_t(n);
            m.q_ = q + 4 + 4 * n;
            {
                std::size_t i = 0;
                XBUFFER_DETAIL_NOVECTOR
                do {
                    Entry& e = es[std::size_t(ix[i])];
#if XBUFFER_SYNC_CHECKS
                    auto& covered = m.cold_->mark[J][std::uint32_t(s[i])].covered;
                    account_departure(e, m.pub_->tick_, covered);
                    covered = m.pub_->tick_;
#endif
                    --e.hold;
                } while (++i < n);
            }
        }

        /// Copy this tick's published bodies for the entities the connection
        /// keeps. Their images and dirty masks were captured before dispatch.
        template <class Msg>
        XBUFFER_DETAIL_INLINE void changes(Msg& m, std::span<const std::int32_t> index, std::span<const std::int32_t> slot) {
            const std::size_t n = index.size();
            if (!n) return;
            Msg::count(n);
            const std::uint32_t tick = m.pub_->tick_;
            Entry* const es = e_.data();
#if XBUFFER_SYNC_CHECKS
            m.check_tick();
            if (slot.size() != n) sd_detail::sync_fail("xsync: changes() takes a slot per index");
            seen_tick_ = tick;
            for (std::size_t r = 0; r < n; ++r) {
                const auto id = std::uint32_t(index[r]);
                m.template check_slot<Msg::conn_type::template index<K>>(std::uint32_t(slot[r]), std::uint64_t(id) + 1);
                const Entry& e = es[id];
                if (e.rtick != tick && e.tick != kSyncNever && e.tick != tick) check_sent(e);
            }
#endif
            if (change_tick_ != tick) return;
            for (const auto id : index) XBUFFER_DETAIL_PREFETCH_WITH_MSVC(&es[std::size_t(id)], 0);
            m.room(4);
            char* sec = m.q_;
            char* q = sec + 4;
            const char* const bodies = m.bodies();
            std::uint32_t count = 0;
            for (std::size_t r = 0; r < n; ++r) {
                Entry& e = es[std::size_t(index[r])];
                if (e.tick != tick) continue;
                const std::size_t len = e.len;
                m.room(q, sec, len + kSyncSlack);
                const char* const src = bodies + e.off;
                if constexpr (ChangeOp >= 64) {
                    if (len <= 64) sd_detail::copy_body(q, src, len);
                    else if (len <= 256) sd_detail::copy_mid(q, src, len);
                    else std::memcpy(q, src, len);
                } else {
                    sd_detail::copy_body(q, src, len);
                }
                sd_detail::store<std::uint32_t>(q, std::uint32_t(slot[r]));
                q += len;
                ++count;
#if XBUFFER_SYNC_CHECKS
                constexpr auto J = Msg::conn_type::template index<K>;
                auto& covered = m.cold_->mark[J][std::uint32_t(slot[r])].covered;
                if (covered != tick) { ++e.sent; covered = tick; }
#endif
            }
            sd_detail::store<std::uint32_t>(sec, sd_detail::section(count, K, XSyncKind::change));
            m.q_ = count ? q : sec;
        }

        /// The form of earlier releases: the source is not used (the bodies
        /// were written by publish). Deprecated; call changes(m, index, slot).
        template <class Msg, class Src>
        [[deprecated("xsync: a dirty table's changes() takes no source; call changes(m, index, slot)")]]
        XBUFFER_DETAIL_INLINE void changes(Msg& m, Src&&, std::span<const std::int32_t> index, std::span<const std::int32_t> slot) {
            changes(m, index, slot);
        }

        /// An enter section: each entity at index enters the client's view
        /// with its whole body (written once per tick, on first use), at a
        /// free slot; out(r, slot) gets the slot the r-th one takes (store it
        /// with the application's record, contract 4). Each entity has one
        /// holder more.
        template <class Msg, class Src, class Out>
        XBUFFER_DETAIL_INLINE void enters(Msg& m, Src&& src, std::span<const std::int32_t> index, Out&& out) {
            constexpr std::size_t J = Msg::conn_type::template index<K>;
            static_assert(J < Msg::conn_type::keyed, "xsync: the connection has no free slots for this table");
            const std::size_t n = index.size();
            if (!n) return;
            Msg::count(n);
            const std::int32_t* const ix = index.data();
            Entry* const es = e_.data();
            {
                std::size_t r = 0;
                XBUFFER_DETAIL_NOVECTOR
                do { XBUFFER_DETAIL_PREFETCH_WITH_MSVC(&es[std::size_t(ix[r])].ktick, 1); } while (++r < n);
            }
#if XBUFFER_SYNC_CHECKS
            m.check_tick();
#endif
            m.room(4 + n * kEnterRoom);
            typename Msg::template Taker<J> take(*m.conn_, *m.cold_);
            char* q = m.q_;
            char* sec = q;
            q += 4;
            const std::uint32_t tick = m.pub_->tick_;
            const char* bodies = m.pub_->bodies_.data();
            std::size_t r = 0;
            do {
                const std::uint32_t i = std::uint32_t(ix[r]);
                Entry& e = es[i];
                if (e.ktick != tick) [[unlikely]] {
                    key<sd_detail::src_arg<Src>>(e, i, *m.pub_, src);
                    bodies = m.pub_->bodies_.data();
                }
                ++e.hold;
                const std::uint32_t klen = e.klen;
                if (klen > EnterOp) [[unlikely]] m.room(q, sec, (n - r) * kEnterRoom + klen);
                const std::uint32_t s = take.take();
#if XBUFFER_SYNC_CHECKS
                m.template check_take<J>(s, i);
#endif
                out(r, s);
                if constexpr (4 + XRecordBody<T>::whole_body::fixed > 64) {
                    std::memcpy(q, bodies + e.koff, klen);
                } else {
                    sd_detail::copy_body(q, bodies + e.koff, klen);
                }
                sd_detail::store<std::uint32_t>(q, s);
                q += klen;
            } while (++r < n);
            take.done();
            sd_detail::store<std::uint32_t>(sec, sd_detail::section(n, K, XSyncKind::enter));
            m.q_ = q;
        }

        /// Drop one slot when its connection closes or starts a new stream.
        /// In checks builds the slot identifies which holder received the last change.
        template <class... F>
        void release([[maybe_unused]] const XSyncPublisher& pub, [[maybe_unused]] XSyncConnCold<F...>& cold,
                     std::uint32_t i, [[maybe_unused]] std::uint32_t slot) {
            static_assert(XSyncConn<F...>::template index<K> < sizeof...(F), "xsync: the connection has no slots for this table");
#if XBUFFER_SYNC_CHECKS
            constexpr auto J = XSyncConn<F...>::template index<K>;
            auto& owner = cold.owner[J];
            if (slot >= owner.size() || owner[slot] != std::uint64_t(i) + 1)
                sd_detail::sync_fail("xsync: the released slot does not hold this entity");
            if (i >= e_.size() || e_[i].hold <= 0) sd_detail::sync_fail("xsync: release of an entity nobody holds");
            account_departure(e_[i], pub.tick(), cold.mark[J][slot].covered);
            owner[slot] = 0;
#endif
            --e_[i].hold;
        }

        /// Release by entity only. With several holders the caller's slot is unknown.
        void release(std::uint32_t i) {
#if XBUFFER_SYNC_CHECKS
            if (i >= e_.size() || e_[i].hold <= 0) sd_detail::sync_fail("xsync: release of an entity nobody holds");
            Entry& e = e_[i];
            if (e.tick != kSyncNever && e.tick == seen_tick_ && e.left < e.h0) ++e.left;
#endif
            --e_[i].hold;
        }

#if XBUFFER_SYNC_CHECKS
        /// Checks contract 2 over every entry whose change body is of tick:
        /// each holder got it (call at the end of a tick, after its messages).
        void verify_delivered(const XSyncPublisher& pub) const {
            for (const Entry& e : e_) if (e.tick == pub.tick_) check_sent(e);
        }
#endif

    private:
        static constexpr std::size_t kEnterRoom = EnterOp + kSyncSlack;

#if XBUFFER_SYNC_CHECKS
        static void account_departure(Entry& e, std::uint32_t tick, std::uint32_t covered) {
            if (e.tick == kSyncNever || covered >= e.tick) return;
            if (e.tick != tick || !e.h0)
                sd_detail::sync_fail("xsync: a departing connection missed an earlier change body (contract 2)");
            --e.h0;
        }
        static void check_sent(const Entry& e) {
            if (e.sent > e.h0 || e.h0 - e.sent > e.left)
                sd_detail::sync_fail("xsync: a connection holding an entity missed its change body (contract 2)");
        }
        std::uint32_t seen_tick_ = kSyncNever;
#endif

        template <class Range, class Src, class Capture>
        void publish_batch(XSyncPublisher& pub, const Range& changed, Src& src, Capture capture) {
            XSyncPublisher::Publication publication(pub, pending_);
#if XBUFFER_SYNC_CHECKS
            seen_tick_ = pub.tick_;
#endif
            if (pub.pending_batch_) [[unlikely]] publish_pending(pub, src, capture);
            // Take a stable copy before sampling the source. A caller can drain
            // its change queue, and a retry can supply an empty or a new range.
            if (!carried_.empty()) [[unlikely]] {
                stage_carried(changed);
            } else if constexpr (requires {
                pending_.assign(std::begin(changed), std::end(changed));
                std::declval<std::uint32_t&>() = *std::begin(changed);
            }) {
                pending_.assign(std::begin(changed), std::end(changed));
            } else {
                pending_.clear();
                for (const auto i : changed) pending_.push_back(std::uint32_t(i));
            }
            if (!pending_.empty()) {
                pub.pending_batch_ = pending_.data();
                publish_pending(pub, src, capture);
            }
        }

        // The next batch after an abandon: carried entities whose work did
        // not throw, the range without those whose work threw, then those.
        template <class Range> XBUFFER_DETAIL_COLD void stage_carried(const Range& changed) {
            const std::size_t first = carried_.size() - carried_lone_;
            pending_.assign(carried_.begin(), carried_.begin() + std::ptrdiff_t(first));
            for (const auto i : changed)
                if (!(e_[std::size_t(std::uint32_t(i))].owed & kLast)) pending_.push_back(std::uint32_t(i));
            pending_.insert(pending_.end(), carried_.begin() + std::ptrdiff_t(first), carried_.end());
            lone_ = carried_lone_;   // only once the batch holds them (staging may throw)
            carried_.clear();
            carried_lone_ = 0;
        }

        // Entries that completed on an earlier attempt keep their body. The
        // remaining entries keep their dirty bits and retry from the same tick,
        // in the same order. The last lone_ entries go one by one at the end.
        template <class Src, class Capture> void publish_pending(XSyncPublisher& pub, Src& src, Capture capture) {
            const std::uint32_t tick = pub.tick_;
            Entry* const es = e_.data();
            const std::size_t n = pending_.size(), head = n - lone_;
            const std::uint32_t* const ix = pending_.data();
            if constexpr (!std::is_same_v<Capture, std::nullptr_t>) capture->prepare(tick, n, e_.size());
            for (std::size_t k = 0; k < head; ++k) XBUFFER_DETAIL_PREFETCH_WITH_MSVC(&es[std::size_t(ix[k])], 0);
            const T* images = nullptr;
            if constexpr (requires { src.images(); }) images = src.images();
            const auto image_at = [&](std::uint32_t i) -> const T* {
                if constexpr (requires { src.images(); }) return images + i;
                else return &src.image(i);
            };
            // Takes the dirty bits of entity i; true when its body is due.
            const auto take = [&](Entry& e, std::uint32_t i) XBUFFER_DETAIL_LAMBDA_INLINE {
                const std::uint64_t bits = src.dirty(i);
                // ptick == tick: this tick's bits are taken (abandon_publication reads it).
                if (e.ptick != tick) { e.old |= e.now; e.now = 0; e.ptick = tick; }
                e.now |= bits;
                return e.hold > 0;
            };
            const auto body = [&](Entry& e, std::uint32_t i) XBUFFER_DETAIL_LAMBDA_INLINE {
                fill<sd_detail::src_arg<Src>>(e, i, pub, src);
                if constexpr (!std::is_same_v<Capture, std::nullptr_t>) {
                    if (e.tick == tick) capture->ids.push_back(i);
                }
            };
            std::size_t k = 0;
#if !XBUFFER_NO_EXCEPTIONS
            try {
#endif
                for (; k < head; ++k) {
                    Entry& e = es[std::size_t(ix[k])];
                    if (e.rtick == tick) continue;  // a prior attempt already captured this entity
                    if (take(e, ix[k])) {
                        const char* const r = reinterpret_cast<const char*>(image_at(ix[k]));
                        [r]<std::size_t... O>(std::index_sequence<O...>) XBUFFER_DETAIL_LAMBDA_INLINE {
                            (XBUFFER_DETAIL_PREFETCH_WITH_MSVC(r + O * 64, 0), ...);
                        }(std::make_index_sequence<(sizeof(T) + 63) / 64>{});
                    }
                }
                for (k = 0; k < head; ++k) {
                    Entry& e = es[std::size_t(ix[k])];
                    if (e.hold > 0 && e.rtick != tick) body(e, ix[k]);
                }
                for (k = head; k < n; ++k) {   // entities whose work threw before
                    Entry& e = es[std::size_t(ix[k])];
                    if (e.rtick != tick && take(e, ix[k])) body(e, ix[k]);
                }
#if !XBUFFER_NO_EXCEPTIONS
            } catch (...) {
                threw_ = ix[k];
                es[std::size_t(ix[k])].owed |= kThrew;
                throw;
            }
#endif
            if (lone_ || threw_ != kNoEntity) [[unlikely]] {
                for (k = 0; k < n; ++k) es[std::size_t(ix[k])].owed &= std::uint8_t(~(kLast | kThrew));
                lone_ = 0;
                threw_ = kNoEntity;
            }
            pending_.clear();
            pub.pending_batch_ = nullptr;
        }

        // The tick's first use of entity i.
        template <class Src> XBUFFER_DETAIL_NOINLINE void fill(Entry& e, std::uint32_t i, XSyncPublisher& pub, Src src) {
            const std::uint32_t tick = pub.tick_;
#if XBUFFER_SYNC_CHECKS
            seen_tick_ = tick;
            if (e.tick != kSyncNever && e.tick != tick) check_sent(e);
#endif
            const std::uint64_t now = e.ptick == tick ? e.now : 0;
            const std::uint64_t old = e.old | (e.ptick == tick ? 0 : e.now);
            const std::uint64_t m = now | old;
            if (m) {
                T& img = src.image(i);
                src.load(i, img, m);
                // Earlier unheld changes only need to catch the image up; bits
                // an abandoned publication owes the holders go out with this
                // tick's.
                if (!old || ((e.owed & kOwed) && e.hold > 0)) {
                    const auto off = std::uint32_t(pub.bodies_.size());
                    const auto len = std::uint32_t(put_change_op(pub.bodies_, i, img, m));
                    e.off = off; e.len = len; e.tick = tick;
                    change_tick_ = tick;
#if XBUFFER_SYNC_CHECKS
                    e.h0 = std::uint32_t(e.hold); e.left = 0; e.sent = 0;
#endif
                }
            }
            // Keep the pending mask until both the source and the encoder succeeded.
            e.now = e.old = 0;
            e.owed &= std::uint8_t(~kOwed);   // kLast stays while the entity is in a batch's last part
            e.rtick = tick;
        }
        // The first use if not yet, then the enter body of this tick. An entity
        // whose bits are owed to its holders enters with its image as they
        // have it; the owed change body reaches the new holder with the rest.
        template <class Src> XBUFFER_DETAIL_NOINLINE void key(Entry& e, std::uint32_t i, XSyncPublisher& pub, Src src) {
            if (e.rtick != pub.tick_ && !((e.owed & kOwed) && e.hold > 0)) fill<Src>(e, i, pub, src);
            e.koff = std::uint32_t(pub.bodies_.size());
            e.klen = std::uint32_t(put_whole_op(pub.bodies_, i, src.image(i)));
            e.ktick = pub.tick_;
        }

        static constexpr std::uint8_t kOwed = 1, kListing = 2, kLast = 4, kListed = 8, kThrew = 16;
        static constexpr std::uint32_t kNoEntity = 0xFFFFFFFFu;

        std::vector<Entry> e_;
        std::vector<std::uint32_t> pending_;   // the batch being published; its last lone_ go one by one
        std::vector<std::uint32_t> carried_;   // left by abandon_publication; its last carried_lone_ threw
        std::size_t lone_ = 0, carried_lone_ = 0;
        std::uint32_t threw_ = kNoEntity;      // the entity whose work threw last
        std::uint32_t change_tick_ = kSyncNever;
    };

    /// A dirty table that exposes the published entities for interest-based routing.
    template <unsigned K, class T, std::size_t ChangeOp = 256, std::size_t EnterOp = 1024>
    class XSyncTrackedDirtyTable : private XSyncDirtyTable<K, T, ChangeOp, EnterOp> {
        using Base = XSyncDirtyTable<K, T, ChangeOp, EnterOp>;
        sd_detail::PublishedIndices published_;
    public:
        using Entry = typename Base::Entry;
        using Base::entry_size, Base::table, Base::size, Base::holders;
        using Base::changes, Base::enters, Base::leaves, Base::release, Base::abandon_publication;
#if XBUFFER_SYNC_CHECKS
        using Base::verify_delivered;
#endif
        void resize(std::size_t n) {
            Base::resize(n);
            published_.ids.clear();
            published_.tick = kSyncNever;
        }
        std::size_t bytes() const noexcept {
            return Base::bytes() + published_.ids.capacity() * sizeof(std::uint32_t);
        }
        template <class Range, class Src> void publish(XSyncPublisher& pub, const Range& changed, Src&& src) {
            this->publish_batch(pub, changed, src, &published_);
        }

        /// Distinct held entities with an encoded change for this tick, in publication order.
        /// Read after publish, before the next publish, resize or tick. An interrupted
        /// publication must be resumed before the list can be observed.
        std::span<const std::uint32_t> published_changes(const XSyncPublisher& pub) const {
            pub.require_message();
            if (!this->pending_.empty()) sd_detail::sync_fail("xsync: finish the table's publication before reading its changes");
            if (published_.tick != pub.tick()) return {};
            return published_.ids;
        }
    };

    // ---- image tables ------------------------------------------------------------------

    /// Entries by id, the id the index (0 to size - 1).
    struct XSyncDense {};
    /// Entries in a ring of a power-of-two size, at id & (size - 1), for ids
    /// that only grow (entities with similar lives): the image's member Id
    /// says which id an entry holds. When a live entity holds the place an id
    /// wants, the ring doubles; a holder whose id is below Src::min_live()
    /// has left the world and its place is reused.
    template <auto Id> struct XSyncRing {};
    /// Images indexed by the full 32-bit id, using a slot for each live id.
    /// The application erases an id once its entity is gone.
    struct XSyncSparse {};

    namespace sd_detail {
        struct NoSparseIndex {};
        template <class Index> struct ring_id { static constexpr bool ring = false; };
        template <auto Id> struct ring_id<XSyncRing<Id>> {
            static constexpr bool ring = true;
            template <class T> static auto get(const T& r) noexcept { return r.*Id; }
        };
        constexpr std::size_t round16(std::size_t n) noexcept { return (n + 15) & ~std::size_t(15); }
    } // namespace sd_detail

    /// Plain records (no containers) compared whole: the image every holder
    /// has sits in the entry, and the tick's first use of an entity compares
    /// it with the record Src loads and writes the members that differ. An
    /// entity nobody uses in a tick keeps its old image; the next use catches
    /// up in one comparison (so every holder must get every body: contract 2).
    ///
    /// Keyed (enters and leaves, slots from the connection) or not (a fixed
    /// table: changes, and enters in key messages; ops carry the id).
    /// Index is XSyncDense (the ref is the id), XSyncRing<&T::id> (growing,
    /// nearby ids), or XSyncSparse (arbitrary 32-bit ids). Align is the
    /// entry's alignment (64 fits one cache line).
    ///
    /// Src provides load(ref, record). For ring and sparse indexes, id(ref)
    /// maps an application handle to a uint32_t id. Only the ring also asks
    /// for min_live(), the lowest id in the world, at most once per tick.
    template <unsigned K, class T, class Index, bool Keyed, std::size_t Align = alignof(T)>
    class XSyncImageTable {
        static_assert(K >= 1 && K < kSyncTables, "xsync: tables 1 to 63");
        static_assert(XRecordBody<T>::plain, "xsync: an image table holds records without containers");
        using RI = sd_detail::ring_id<Index>;
        static constexpr bool kRing = RI::ring;
        static constexpr bool kSparse = std::is_same_v<Index, XSyncSparse>;
        static_assert(kRing || kSparse || std::is_same_v<Index, XSyncDense>,
                      "xsync: Index is XSyncDense, XSyncRing<&T::id> or XSyncSparse");
        static constexpr std::size_t kMaxSparseImages = std::numeric_limits<std::int32_t>::max();

    public:
        struct alignas(Align) Entry : sd_detail::EntryHead {
            T image{};
        };
        static constexpr std::size_t entry_size = sizeof(Entry);
        static constexpr unsigned table = K;

        /// Start over with room for n entries (rounded up for a ring).
        void resize(std::size_t n) {
            if constexpr (kSparse) {
                if (n > kMaxSparseImages) XBUFFER_THROW(std::length_error("xsync: too many sparse images"));
                XSyncSlots slots;
                slots.reserve(n);
                e_.assign(n, Entry{});
                sparse_ = std::move(slots);
            } else {
                if constexpr (kRing) n = std::bit_ceil(std::max<std::size_t>(n, 1));
                e_.assign(n, Entry{});
                ml_tick_ = kSyncNever;
            }
        }
        std::size_t capacity() const noexcept { return e_.size(); }
        std::size_t bytes() const noexcept {
            const std::size_t images = e_.capacity() * sizeof(Entry);
            if constexpr (kSparse) return images + sparse_.capacity_bytes();
            else return images;
        }
        /// The entity's first lookup is fetched now.
        void prefetch(std::uint32_t id) const noexcept {
            if constexpr (kSparse) sparse_.prefetch(id);
            else if constexpr (kRing) XBUFFER_DETAIL_PREFETCH_WITH_MSVC(&e_[id & (e_.size() - 1)], 1);
            else XBUFFER_DETAIL_PREFETCH_WITH_MSVC(&e_[id], 1);
        }
        /// Forget an entity, to reclaim its storage. The next use of its id
        /// starts with a fresh image and reuses a vacant slot. Returns whether
        /// the table held the id.
        ///
        /// Precondition (the table keeps no holder count and cannot check
        /// it): in a keyed table every connection has left the entity, has
        /// closed, or has started a new stream; in a fixed table the id is not
        /// used again by a stream that began before the erase. Otherwise a
        /// holder keeps the old image while the table starts from the fresh
        /// one, and that holder stays out of date for good.
        bool erase(std::uint32_t id) requires kSparse {
            const std::int64_t slot = sparse_.find(id);
            if (slot < 0) return false;
            sparse_.leave(id, slot);
            e_[std::size_t(slot)] = Entry{};
            return true;
        }

        /// A leave section (keyed tables): the slots that leave.
        template <class Msg> XBUFFER_DETAIL_INLINE void leaves(Msg& m, std::span<const std::int32_t> slot) requires Keyed {
            constexpr std::size_t J = Msg::conn_type::template index<K>;
            static_assert(J < Msg::conn_type::keyed, "xsync: the connection has no free slots for this table");
            const std::size_t n = slot.size();
            if (!n) return;
            Msg::count(n);
#if XBUFFER_SYNC_CHECKS
            m.check_tick();
            if (m.ln_.template at<J>()) sd_detail::sync_fail("xsync: two leave sections of one table in a message");
            for (std::size_t i = 0; i < n; ++i) m.template check_slot<J>(std::uint32_t(slot[i]), 0);
#endif
            m.room(4 + 4 * n);
            char* const q = m.q_;
            sd_detail::store<std::uint32_t>(q, sd_detail::section(n, K, XSyncKind::leave));
            const std::int32_t* const s = slot.data();
            XBUFFER_DETAIL_NOVECTOR
            for (std::size_t i = 0; i < n; ++i) sd_detail::store<std::uint32_t>(q + 4 + 4 * i, std::uint32_t(s[i]));
            m.loff_.template at<J>() = std::uint32_t(q + 4 - m.out_->data());
            m.ln_.template at<J>() = std::uint32_t(n);
            m.q_ = q + 4 + 4 * n;
        }

        /// A change section (keyed): for each ref the client holds (at slot),
        /// the members that changed since its image, if any.
        template <class Msg, class Src>
        XBUFFER_DETAIL_INLINE void changes(Msg& m, Src&& src, std::span<const std::int32_t> ref, std::span<const std::int32_t> slot) requires Keyed {
            const std::size_t n = ref.size();
            if (!n) return;
            Msg::count(n);
#if XBUFFER_SYNC_CHECKS
            m.check_tick();
            if (slot.size() != n) sd_detail::sync_fail("xsync: changes() takes a slot per ref");
            for (std::size_t r = 0; r < n; ++r)
                m.template check_slot<Msg::conn_type::template index<K>>(std::uint32_t(slot[r]),
                    std::uint64_t(id_of(src, std::uint32_t(ref[r]))) + 1);
#endif
            const std::int32_t* const rf = ref.data();
            const std::int32_t* const sl = slot.data();
            m.room(4 + n * kChangeRoom);
            char* q = m.q_;
            char* const sec = q;
            q += 4;
            const std::uint32_t tick = m.pub_->tick_;
            Entry* es = e_.data();
            std::size_t mk = e_.size() - 1;
            std::uint32_t k = 0;
            // The sections of this table keep few values live (bodies read per
            // op, no list prefetch): they inline into the caller's send, and one
            // more live value here moves the caller's own pointers to the stack
            // (GCC: about 13 more loads and stores per message, peace delta).
            for (std::size_t r = 0; r < n; ++r) {
                const std::uint32_t rr = std::uint32_t(rf[r]);
                Entry* e = find(es, mk, rr, tick, *m.pub_, src);
                std::memcpy(q, m.bodies() + e->off, kChangeOp);
                sd_detail::store<std::uint32_t>(q, std::uint32_t(sl[r]));
                q += e->len;
                k += e->len != 0;
            }
            sd_detail::store<std::uint32_t>(sec, sd_detail::section(k, K, XSyncKind::change));
            m.q_ = k ? q : sec;
        }
        /// A change section (fixed tables): for each id, the members that
        /// changed since its image, if any.
        template <class Msg, class Src>
        XBUFFER_DETAIL_INLINE void changes(Msg& m, Src&& src, std::span<const std::int32_t> id) requires (!Keyed) {
            const std::size_t n = id.size();
            if (!n) return;
            Msg::count(n);
#if XBUFFER_SYNC_CHECKS
            m.check_tick();
#endif
            const std::int32_t* const ids = id.data();
            m.room(4 + n * kChangeRoom);
            char* q = m.q_;
            char* const sec = q;
            q += 4;
            const std::uint32_t tick = m.pub_->tick_;
            Entry* es = e_.data();
            std::size_t mk = e_.size() - 1;
            std::uint32_t k = 0;
            for (std::size_t r = 0; r < n; ++r) {
                const Entry* e = find(es, mk, std::uint32_t(ids[r]), tick, *m.pub_, src);
                if (e->len) { sd_detail::copy_body(q, m.bodies() + e->off, e->len); q += e->len; ++k; }
            }
            sd_detail::store<std::uint32_t>(sec, sd_detail::section(k, K, XSyncKind::change));
            m.q_ = k ? q : sec;
        }

        /// An enter section (keyed): each ref enters with its whole record at a
        /// free slot; out(r, slot) gets the slot of the r-th (contract 4).
        template <class Msg, class Src, class Out>
        XBUFFER_DETAIL_INLINE void enters(Msg& m, Src&& src, std::span<const std::int32_t> ref, Out&& out) requires Keyed {
            constexpr std::size_t J = Msg::conn_type::template index<K>;
            static_assert(J < Msg::conn_type::keyed, "xsync: the connection has no free slots for this table");
            const std::size_t n = ref.size();
            if (!n) return;
            Msg::count(n);
#if XBUFFER_SYNC_CHECKS
            m.check_tick();
#endif
            const std::int32_t* const rf = ref.data();
            m.room(4 + n * kEnterRoom);
            typename Msg::template Taker<J> take(*m.conn_, *m.cold_);
            char* q = m.q_;
            sd_detail::store<std::uint32_t>(q, sd_detail::section(n, K, XSyncKind::enter));
            q += 4;
            const std::uint32_t tick = m.pub_->tick_;
            Entry* es = e_.data();
            std::size_t mk = e_.size() - 1;
            for (std::size_t r = 0; r < n; ++r) {
                const std::uint32_t rr = std::uint32_t(rf[r]);
                const Entry* e = find(es, mk, rr, tick, *m.pub_, src);
                const std::uint32_t s = take.take();
#if XBUFFER_SYNC_CHECKS
                m.template check_take<J>(s, id_of(src, rr));
#endif
                out(r, s);
                sd_detail::store<std::uint32_t>(q, s);
                q = XRecordBody<T>::put_whole(q + 4, e->image);
            }
            take.done();
            m.q_ = q;
        }
        /// An enter section (fixed tables, key messages): each id with its
        /// whole record.
        template <class Msg, class Src>
        XBUFFER_DETAIL_INLINE void enters(Msg& m, Src&& src, std::span<const std::int32_t> id) requires (!Keyed) {
            const std::size_t n = id.size();
            if (!n) return;
            Msg::count(n);
#if XBUFFER_SYNC_CHECKS
            m.check_tick();
#endif
            const std::int32_t* const ids = id.data();
            m.room(4 + n * kEnterRoom);
            char* q = m.q_;
            sd_detail::store<std::uint32_t>(q, sd_detail::section(n, K, XSyncKind::enter));
            q += 4;
            const std::uint32_t tick = m.pub_->tick_;
            Entry* es = e_.data();
            std::size_t mk = e_.size() - 1;
            for (std::size_t r = 0; r < n; ++r) {
                const std::uint32_t i = std::uint32_t(ids[r]);
                const Entry* e = find(es, mk, i, tick, *m.pub_, src);
                sd_detail::store<std::uint32_t>(q, id_of(src, i));
                q = XRecordBody<T>::put_whole(q + 4, e->image);
            }
            m.q_ = q;
        }

    private:
        // An op's bytes at most (id, mask, every member), copied whole.
        static constexpr std::size_t kChangeOp = sd_detail::round16(4 + XRecordBody<T>::diff_room);
        static constexpr std::size_t kChangeRoom = kChangeOp + kSyncSlack;
        static constexpr std::size_t kEnterRoom = 4 + XRecordBody<T>::whole_body::fixed + kSyncSlack;

        template <class Src> static std::uint32_t id_of(Src& src, std::uint32_t ref) {
            if constexpr (kRing || kSparse) return std::uint32_t(src.id(ref));
            else return ref;
        }
        // The entry of ref, used this tick: the hot test inline, the rest not.
        template <class Src>
        XBUFFER_DETAIL_INLINE Entry* find(Entry*& es, std::size_t& mk, std::uint32_t ref, std::uint32_t tick, XSyncPublisher& pub, Src& src) {
            if constexpr (kRing) {
                const std::uint32_t id = std::uint32_t(src.id(ref));
                Entry* e = &es[id & mk];
                if (std::uint32_t(RI::get(e->image)) != id || e->tick != tick) [[unlikely]] {
                    e = &fill<sd_detail::src_arg<Src&>>(ref, id, pub, src);
                    es = e_.data();
                    mk = e_.size() - 1;
                }
                return e;
            } else if constexpr (kSparse) {
                const std::uint32_t id = id_of(src, ref);
                const std::int64_t slot = sparse_.find(id);
                if (slot >= 0) [[likely]] {
                    Entry* e = &es[std::size_t(slot)];
                    if (e->tick == tick) [[likely]] return e;
                }
                Entry& e = fill_sparse<sd_detail::src_arg<Src&>>(ref, id, slot, pub, src);
                es = e_.data();
                return &e;
            } else {
                Entry* e = &es[ref];
                if (e->tick != tick) [[unlikely]] fill<sd_detail::src_arg<Src&>>(ref, ref, pub, src);
                return e;
            }
        }
        // The tick's first use of id (ref, for Src): a new entry takes the
        // record as its image (no body); a known one writes what differs.
        template <class Src> XBUFFER_DETAIL_NOINLINE Entry& fill(std::uint32_t ref, std::uint32_t id, XSyncPublisher& pub, Src src) {
            Entry* e;
            if constexpr (kRing) {
                e = &e_[id & (e_.size() - 1)];
                if (e->tick != kSyncNever && std::uint32_t(RI::get(e->image)) != id) {
                    if (RI::get(e->image) >= min_live(pub, src)) e = &grow(id, pub, src);
                    else *e = Entry{};
                }
            } else e = &e_[id];
            if (e->tick != pub.tick_) update_image(*e, ref, id, pub, src);
            return *e;
        }

        template <class Src> XBUFFER_DETAIL_NOINLINE Entry& fill_sparse(
            std::uint32_t ref, std::uint32_t id, std::int64_t slot, XSyncPublisher& pub, Src src) requires kSparse {
            if (slot < 0) {
                slot = sparse_.enter(id, [&](std::int64_t next) {
                    const std::size_t i = std::size_t(next);
                    if (i >= kMaxSparseImages) XBUFFER_THROW(std::length_error("xsync: too many sparse images"));
                    if (i >= e_.size()) e_.resize(i + 1);
                });
            }
            Entry& e = e_[std::size_t(slot)];
            update_image(e, ref, id, pub, src);
            return e;
        }

        template <class Src> XBUFFER_DETAIL_INLINE static void update_image(
            Entry& e, std::uint32_t ref, std::uint32_t id, XSyncPublisher& pub, Src& src) {
            XBUFFER_INDETERMINATE T img;
            src.load(ref, img);
            XSyncOut& b = pub.bodies_;
            e.off = std::uint32_t(b.size());
            if (e.tick == kSyncNever) {
                (void)b.tail(kChangeOp + kSyncSlack);   // changes() reads kChangeOp bytes at off
                e.image = img;
                e.len = 0;
            } else {
                e.len = std::uint32_t(put_diff_op(b, id, img, e.image));
            }
            e.tick = pub.tick_;
        }
        template <class Src> auto min_live(XSyncPublisher& pub, Src& src) {
            if (ml_tick_ != pub.tick_) { ml_tick_ = pub.tick_; ml_ = decltype(ml_)(src.min_live()); }
            return ml_;
        }
        // A live entity holds id's place: the ring doubles until every live
        // entry has a place of its own. Returns id's (new) entry.
        template <class Src> Entry& grow(std::uint32_t id, XSyncPublisher& pub, Src& src) requires kRing {
            for (std::size_t n = e_.size() * 2;; n *= 2) {
                std::vector<Entry> r(n);
                bool ok = true;
                for (const Entry& e : e_) {
                    if (e.tick == kSyncNever || RI::get(e.image) < min_live(pub, src)) continue;
                    Entry& to = r[std::size_t(std::uint32_t(RI::get(e.image))) & (n - 1)];
                    if (to.tick != kSyncNever) { ok = false; break; }
                    to = e;
                }
                if (!ok || r[id & (n - 1)].tick != kSyncNever) continue;
                e_.swap(r);
                return e_[id & (n - 1)];
            }
        }

        std::vector<Entry> e_;
        std::uint32_t ml_tick_ = kSyncNever;
        std::conditional_t<kRing, std::int64_t, std::uint32_t> ml_ = 0;
        XBUFFER_DETAIL_NO_UNIQUE_ADDRESS std::conditional_t<kSparse, XSyncSlots, sd_detail::NoSparseIndex> sparse_;
    };

} // namespace xbuffer::xsync

#endif
