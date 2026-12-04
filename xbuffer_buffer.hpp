#ifndef XBUFFER_BUFFER_HPP
#define XBUFFER_BUFFER_HPP

// XUntypedBuffer (one root object per buffer: make, save, load and reload with
// validation), XBuffer<T> and XByteView. Part of
// xbuffer.hpp; include that header. API: docs/USER_GUIDE.md.

#include "xbuffer_schema_hash.hpp"

namespace xbuffer {
    // XUntypedBuffer -- Single root object per buffer (make/root/has_root).
    // ========================================================================
    namespace detail {
        // save_compact's admission (xbuffer_verified_paths.hpp).
        template <class U> consteval bool compact_direct_supported();
        // The payload bytes of save_compact's image (xbuffer_verified_paths.hpp).
        template <class T> std::size_t measure_compact(const T& root, std::size_t limit, std::uint32_t slack_div) noexcept;

        // XUntypedBuffer::relayout: the image is written with this slack
        // (XCompactOptions::slack_div), and relayout_advised measures with it.
        inline constexpr std::uint32_t relayout_slack_div = 8;
        // The thread's relayout scratch is kept up to this capacity.
        inline constexpr std::size_t relayout_scratch_keep_max = std::size_t(256) * 1024;
#if XBUFFER_THREAD_CACHES
        inline bool& relayout_scratch_available() noexcept {
            static thread_local bool available = true;  // trivial: outlives the scratch
            return available;
        }
        struct RelayoutScratch {
            std::string image;
            ~RelayoutScratch() { relayout_scratch_available() = false; }
        };
        // The thread's relayout scratch; null once it is destroyed (a
        // relayout from a later thread_local destructor uses its own).
        inline std::string* relayout_thread_scratch() noexcept {
            if (!relayout_scratch_available()) return nullptr;
            static thread_local RelayoutScratch scratch;
            return &scratch.image;
        }
#else
        // No per-thread caches (XBUFFER_THREAD_CACHES): each relayout uses
        // its own scratch.
        constexpr std::string* relayout_thread_scratch() noexcept { return nullptr; }
#endif

        // Internal friend bridge; no Core/container/wire field is added.
        struct VerifiedPathsAccess {
            using Identity = XBufferCore::OwnerRecordPtr;
            static Identity identity(XBufferCore& source) { return source.owner_identity(); }
            // A template like owner_identity_v: instantiated only where it is called.
            template <class Core>
            static vstatus identity_v(Core& source, Identity& out) { return source.owner_identity_v(out); }
            static XBufferCore& owner(const Identity& value) { return XBufferCore::require_record_owner(value); }
            static vstatus owner_v(const Identity& value, XBufferCore*& out) {
                return XBufferCore::require_record_owner_v(value, out);
            }
            template<class T> static XWireHeader header(XBufferCore&);
            template<class T, bool ImageDirectory = true> static vstatus header_v(XBufferCore&, XWireHeader&);
            // A compact wire walks the live graph and writes its own free
            // state: with pin quarantine its header check does not recompute
            // the buffer's free directory (inside a scope that would make the
            // held blocks reusable). Other builds keep the recomputation.
            static constexpr bool compact_rebuilds_directory = !pin_quarantine;
            template<class T> static void save_into(XBufferCore&, std::string&, XSaveOptions);
            template<class T> static vstatus save_into_v(XBufferCore&, std::string&, XSaveOptions);
            template<class T> static vstatus save_quarantined_into_v(XBufferCore&, std::string&, XSaveOptions);
            template<class T> static bool write_reserved_checkpoint(XBufferCore&, std::string&, XWireEmission);
            template<class T, bool Band> static bool save_small_into(XBufferCore&, std::string&, XWireEmission);
            template<class T> static void save_into_general(XBufferCore&, std::string&, XSaveOptions);
            template<class T> static vstatus save_into_general_v(XBufferCore&, std::string&, XSaveOptions);
            template<class T> static vstatus save_zero_into_v(XBufferCore&, std::string&, bool);
            template<class T> static bool save_watched_into(XBufferCore&, std::string&);
            template<class T> static vstatus save_watched_into_v(XBufferCore&, std::string&, bool&);
            template<class T> static bool save_root_spare_into(XBufferCore&, std::string&);
            template<class T> static vstatus save_root_spare_into_v(XBufferCore&, std::string&, bool&);
            template<class T> static bool auto_compact(XBufferCore&);
            template<class T> static void rebuild_free_table(T&, XBufferCore&);
            template<class T> static vstatus rebuild_free_table_v(T&, XBufferCore&);
            template<class T> static bool try_save_compact_into(XBufferCore&, std::string&, std::uint32_t);
            template<class T> static void save_compact_into(XBufferCore&, std::string&, XCompactOptions);
            template<class T> static vstatus save_compact_into_v(XBufferCore&, std::string&, XCompactOptions);
            template<class T, class... M> static void save_composed_into(XBufferCore&, std::string&, XCompactOptions,
                                                                         const XAssign<M>&...);
            template<class T, class... M> static vstatus save_composed_into_v(XBufferCore&, std::string&, XCompactOptions,
                                                                              const XAssign<M>&...);
            template<bool At, class... M> static vstatus compact_output_disjoint_v(const XBufferCore&, std::size_t,
                                                                                    const std::string&, const XAssign<M>&...);
            template<class T, class... M> static vstatus save_compact_span_v(XBufferCore&, std::size_t, std::span<char>,
                                                                             XCompactOptions, std::size_t&, const XAssign<M>&...);
            template<bool At, class T, class... M> static vstatus save_compact_at_v(XBufferCore&, std::string&, std::size_t,
                                                                                    XCompactOptions, const XAssign<M>&...);
        };
    }

    template <typename T> class VerifiedReloadToken;
} // namespace xbuffer

#include "xbuffer_proxy.hpp"

namespace xbuffer {
    // The bytes of a wire or delta as the load, reload and apply entries take
    // them: a std::string, a std::string_view or anything that converts to
    // std::span<const std::byte>. A view: the bytes must outlive the call.
    class XByteView {
    public:
        template <typename S>
            requires std::is_convertible_v<const S&, std::string_view>
        XByteView(const S& text) noexcept : bytes_(bytes_of(text)) {}

        template <typename R>
            requires std::is_convertible_v<const R&, std::span<const std::byte>>
        XByteView(const R& bytes) noexcept : bytes_(bytes) {}

        operator std::span<const std::byte>() const noexcept { return bytes_; }

    private:
        static std::span<const std::byte> bytes_of(std::string_view text) noexcept {
            return {reinterpret_cast<const std::byte*>(text.data()), text.size()};
        }

        std::span<const std::byte> bytes_;
    };

    class XUntypedBuffer : public XBufferCore {
    public:
        XUntypedBuffer() = default;

        explicit XUntypedBuffer(std::size_t size)
            : XBufferCore(size) {}

        XUntypedBuffer(const char* data, std::size_t size)
            : XBufferCore(data, size)
        {
            typed_root_access_allowed_ = false;
        }

        XUntypedBuffer(const char* data, std::size_t size, std::size_t max_reserved)
            : XBufferCore(data, size, max_reserved)
        {
            typed_root_access_allowed_ = false;
        }

        XUntypedBuffer(const char* data, std::size_t size, MaximumCapacity cap)
            : XBufferCore(data, size, cap) {
            typed_root_access_allowed_ = false;
        }

        XUntypedBuffer(WirePayload wire, std::size_t size, MaximumCapacity cap)
            : XBufferCore(wire, size, cap) {
            typed_root_access_allowed_ = false;
        }

        /// Legacy minimum reservation hint. Use maximum_capacity() for a hard limit.
        struct MaxCapacity { std::size_t value; };
        static MaxCapacity max_capacity(std::size_t bytes) { return {bytes}; }

        XUntypedBuffer(std::size_t size, MaxCapacity cap)
            : XBufferCore(size, cap.value) {}

        XUntypedBuffer(std::size_t size, MaximumCapacity cap)
            : XBufferCore(size, cap) {}

        void swap(XUntypedBuffer& other) noexcept {
            if (this == &other) return;
            XBufferCore::swap(other);
            reload_scratch_.swap(other.reload_scratch_);
            std::swap(direct_reload_open_, other.direct_reload_open_);
        }

        friend void swap(XUntypedBuffer& a, XUntypedBuffer& b) noexcept { a.swap(b); }

        template <typename T>
        static XUntypedBuffer create(std::size_t reserve_bytes = 4096) {
            XUntypedBuffer xbuf(reserve_bytes);
            (void)xbuf.template make<T>();
            return xbuf;
        }

        template <typename T>
        static XUntypedBuffer create(std::size_t initial_bytes, MaximumCapacity cap) {
            XUntypedBuffer xbuf(initial_bytes, cap);
            (void)xbuf.template make<T>();
            return xbuf;
        }

        /// Non-throwing buffer creation (safe in -fno-exceptions builds).
        template <typename T>
        static XResult<XUntypedBuffer> try_create(std::size_t reserve_bytes = 4096) {
            XUntypedBuffer xbuf;
            return detail::try_v_into(xbuf, [&]() -> detail::vstatus {
                XBUFFER_VTRY(xbuf.init_fresh_default_v(reserve_bytes));
                return xbuf.template make_v<T>();
            });
        }

        template <typename T>
        static XResult<XUntypedBuffer> try_create(std::size_t initial_bytes, MaximumCapacity cap) {
            XUntypedBuffer xbuf;
            return detail::try_v_into(xbuf, [&]() -> detail::vstatus {
                XBUFFER_VTRY(xbuf.init_fresh_v(initial_bytes, cap));
                return xbuf.template make_v<T>();
            });
        }

        /// Create the root object. Growth/shrink/save retain its address;
        /// replacing this buffer's storage or destroying it invalidates the pointer.
        template<typename T>
        T* make() { return make_inline<T>(); }

    private:
        template <typename T>
        detail::vstatus make_v() {
            static_assert(detail::member_types_explained_v<T> && is_byte_copy_safe_v<T>,
                "Type is not byte-copy safe. "
                "Allowed: primitives, XString, XVector<T>, XMap<K,V>, XSet<T>, "
                "or structs composed of these.");
            if (!arena()) XBUFFER_VFAIL(XException, XErrc::invalid_state, "make<T>(): buffer has no arena");
            if (arena()->used_end != root_at) {
                XBUFFER_VFAIL(XException, XErrc::invalid_state, "make<T>(): root object already exists. "
                    "Call root<T>() to access the existing object.");
            }
            using StorageT = detail::root_storage_t<T>;
            if constexpr (sizeof(StorageT) > MAX_PAYLOAD)
                XBUFFER_VFAIL(XBadAlloc, XErrc::capacity_exceeded, detail::payload_limit_message);
            const size_type root_block = arena_header::block_size(static_cast<std::uint32_t>(sizeof(StorageT)));
            const XErrc room = (this->growth_policy() == XGrowPolicy::Relocating)
                ? this->make_room(root_block)
                : this->reserve_in_place(root_block);
            if (room != XErrc::ok) XBUFFER_VFAIL(XBadAlloc, room, detail::arena_failure_message);
#if XBUFFER_NO_EXCEPTIONS
            const XErrc err = detail::run_fail_soft([&] { (void)detail::construct_root<T>(*this); });
            if (err != XErrc::ok) {
                clear_used_payload();
                XBUFFER_VFAIL(XBadAlloc, err, detail::arena_failure_message);
            }
#else
            (void)detail::construct_root<T>(*this);
#endif
            typed_root_access_allowed_ = true;
            this->template bind_root<T>();
            if constexpr (has_schema_name_v<T>) write_fingerprint<T>();
            return detail::vok();
        }
        // make<T>()'s body; reset<T>() inlines it after its reset_arena.
        template<typename T>
        XBUFFER_DETAIL_INLINE T* make_inline() {
            static_assert(detail::member_types_explained_v<T> && is_byte_copy_safe_v<T>,
                "Type is not byte-copy safe. "
                "Allowed: primitives, XString, XVector<T>, XMap<K,V>, XSet<T>, "
                "or structs composed of these.");
            if (!arena()) XBUFFER_THROW(XException(XErrc::invalid_state, "make<T>(): buffer has no arena"));
            if (arena()->used_end != root_at) {
                XBUFFER_THROW(XException(XErrc::invalid_state, "make<T>(): root object already exists. "
                    "Call root<T>() to access the existing object."));
            }
            auto* result = detail::construct_root<T>(*this);
            typed_root_access_allowed_ = true;
            this->template bind_root<T>();
            if constexpr (has_schema_name_v<T>) write_fingerprint<T>();
            return result;
        }

    private:
        // An open pin scope of edit, build or read. Bare (the pin flag, see
        // XBufferCore::pin_bare_free): a block made while it is open takes
        // it over and the close exits that block. Counted: entered on the
        // lineage's block (ctl; null when the entry failed and nothing is
        // to exit), which follows the content if this XUntypedBuffer is moved
        // meanwhile. edit and read inline f once, after whichever entry;
        // build once more in its retry (build_again).
        struct PinScope {
            XBufferCore* core;
            detail::XCtl* ctl;
            bool bare;
            bool open = true;
            XBUFFER_DETAIL_INLINE PinScope(XBufferCore& owner, detail::XCtl* entered, bool is_bare) noexcept
                : core(&owner), ctl(entered), bare(is_bare) {}
            XBUFFER_DETAIL_INLINE ~PinScope() {
                if (open) (void)close();
            }
            PinScope(const PinScope&) = delete;
            PinScope& operator=(const PinScope&) = delete;
            // Closes the scope. False: a failure was recorded inside it (a
            // counted scope: the buffer's state as the scope ends).
            XBUFFER_DETAIL_INLINE bool close() noexcept {
                open = false;
                if (bare) [[likely]] return core->pin_close_bare();
                return close_counted(core, ctl);
            }
            XBUFFER_DETAIL_NOINLINE static bool close_counted(XBufferCore* core, detail::XCtl* ctl) noexcept {
                const bool ok = core->ok();
                XBufferCore::pin_exit(ctl);
                return ok;
            }
        };
        template<typename T>
        T* find_verified_root_ptr() noexcept {
            if (this->template root_is<T>()) [[likely]] return detail::image_root<std::remove_cv_t<T>>(*this);
            if (!typed_root_access_allowed_) return nullptr;
            if (this->root_named() && !matches_schema<T>()) return nullptr;
            return detail::find_root<T>(*this);
        }

        // The root for a pin scope, after the entry move and the room for
        // `expected_growth` (see edit). A payload that may move moves now, as
        // it cannot inside the scope; one that does not move (or an open
        // scope) grows in place up to the limit, as an Explicit buffer does
        // not grow inside the scope. Room that cannot be made is left to the
        // operation inside, which fails as without it.
        template<typename T>
        T* pin_root(size_type expected_growth) {
            size_type want = expected_growth;
            if (!pinned() && !address_stable()) {
                const size_type used = arena() ? static_cast<size_type>(arena()->used_end) : 0;
                const size_type limit = reservation_limit();
                if (used > limit / 2) want = std::max(want, limit - used + 1u);
            }
            if (want != 0) (void)make_room(want);
            T* root_ptr = find_verified_root_ptr<T>();
            if (!root_ptr) record_error(XErrc::no_root);
            return root_ptr;
        }

    public:
        // The root: when the root key is T's (make<T>(), a verified load of
        // T, reset<T>(), a clone of such a buffer) it is at root_at, read
        // with one compare. Anything else takes the checked path.
        template<typename T>
        T& root() {
            if (this->template root_is<T>()) [[likely]] return *detail::image_root<std::remove_cv_t<T>>(*this);
            return root_checked<T>();
        }

    private:
        // root<T>()'s checked path, out of line so the compare above stays
        // a compare and a load where it is inlined: a root read through
        // another type (one of the same fingerprint, or any type when the
        // bound root type has no schema name), or a failure.
        template<typename T>
        XBUFFER_DETAIL_NOINLINE T& root_checked() {
            require_typed_root_access(
                "root<T>(): typed root access requires local construction or load_verified<T>(); "
                "use unsafe_root<T>() only for trusted raw payloads");
            require_schema_match<T>("root<T>(): schema mismatch for requested root type");
            T* ptr = detail::find_root<T>(*this);
            if (!ptr) {
                XBUFFER_THROW(XException(XErrc::no_root, "root<T>(): no root object in buffer. "
                    "Call make<T>() first or check with has_root<T>()."));
            }
            return *ptr;
        }

    public:
        // ---- proxies and pin scopes (xbuffer_proxy.hpp)

        // A proxy of the root: valid across moves of the payload (and of this
        // XUntypedBuffer object); fail-soft. An empty proxy when the buffer has no
        // root of type T.
        template<typename T>
        XRef<T> ref() noexcept {
            T* root_ptr = find_verified_root_ptr<T>();
            auto* ctl = root_ptr ? control() : nullptr;
            if (!ctl) return XRef<T>();
            return XRef<T>(proxy_detail::Anchor(ctl),
                           proxy_detail::RootPath{static_cast<std::uint32_t>(
                               reinterpret_cast<char*>(root_ptr) - data())});
        }

        // Pin scope: f(T& root) with plain references at plain speed. The
        // payload does not move while it runs (an operation that would need
        // to fails with `borrowed`), and blocks the containers retire are
        // reused only after it. On entry the buffer makes room for
        // `expected_growth` bytes, on every kind of storage (a buffer that
        // may move cannot move inside the scope, and an Explicit buffer does
        // not grow inside it), and a Relocating buffer whose reservation is
        // more than half used moves first. False when an operation inside failed
        // (the first failure is error()); the failing operation has no
        // effect, and with exceptions the rest of f is skipped.
        // f may not return a pointer, reference, string_view or span.
        template<typename T, typename F>
        XBUFFER_DETAIL_INLINE bool edit(F&& f, size_type expected_growth = 0) {
            using R = std::invoke_result_t<F&, T&>;
            static_assert(std::is_void_v<R>,
                "edit(f): f must return void (a value made inside may point into the payload; "
                "use read(f) to compute a value)");
            // Fast entry: no growth asked, the root key is T's (the root is
            // at root_at) and nothing has to happen first (edit_quiet: no
            // block, no open scope, a payload that stays put). The scope is
            // bare: the pin flag.
            ScopeEntry<T> entry;
            if (expected_growth == 0 && this->template root_is<T>() && this->edit_quiet()) [[likely]] {
                entry = {detail::image_root<std::remove_cv_t<T>>(*this), nullptr};
                this->pin_open_bare();
            } else {
                entry = edit_enter<T>(expected_growth);
                if (!entry.root) return false;
            }
#if XBUFFER_NO_EXCEPTIONS
            PinScope scope(*this, entry.ctl, entry.ctl == nullptr);
            record_error(detail::run_fail_soft([&] { f(*entry.root); }));
            return scope.close();
#else
            try {
                f(*entry.root);
            } catch (...) {
                return edit_catch_and_close(entry.ctl);
            }
            if (entry.ctl == nullptr) [[likely]] return this->pin_close_bare();
            return PinScope::close_counted(this, entry.ctl);
#endif
        }

    private:
#if !XBUFFER_NO_EXCEPTIONS
        XBUFFER_DETAIL_COLD bool edit_catch_and_close(detail::XCtl* ctl) {
            try {
                throw;
            } catch (const XException& e) {
                record_error(e.code() == XErrc::unspecified ? XErrc::out_of_storage : e.code());
            } catch (const std::bad_alloc&) {
                record_error(XErrc::host_allocation_failed);
            } catch (...) {
                if (ctl == nullptr) (void)this->pin_close_bare();
                else (void)PinScope::close_counted(this, ctl);
                throw;
            }
            if (ctl == nullptr) return this->pin_close_bare();
            return PinScope::close_counted(this, ctl);
        }
#endif
        // An entered scope of edit or build: the root, and the block the
        // scope counts on (null: a bare scope). A null root: nothing entered.
        template<typename T>
        struct ScopeEntry {
            T* root;
            detail::XCtl* ctl;
        };
        // edit's entry when something has to happen first: a failed buffer
        // refuses, a payload that may move moves (pin_root), a nested scope
        // counts on the lineage's block.
        template<typename T>
        XBUFFER_DETAIL_NOINLINE ScopeEntry<T> edit_enter(size_type expected_growth) {
            if (!ok()) return {nullptr, nullptr};
            T* root_ptr = pin_root<T>(expected_growth);
            if (!root_ptr || !pin_enter()) return {nullptr, nullptr};
            return {root_ptr, control()};
        }

    public:

        // A message in one step, for senders that fill a new one each time:
        // reset<T>(), then f(T& root) in a pin scope entered with the fresh
        // root (no root lookup and no entry move: the emptied payload is at
        // its smallest). Otherwise as edit<T>(f, expected_growth): the same
        // fail-soft result, and f must return void. A failed buffer starts
        // over (reset replaces its content and clears the failure).
        //
        // A Relocating buffer whose reservation turns out too small (the
        // payload cannot move inside the scope) is built again: reset, a
        // reservation of at least twice the size reached, and f once more,
        // until it fits or the buffer is at its maximum. So f may run more
        // than once: it must only write into the buffer (no side effects
        // outside it that a second run would repeat). The larger reservation
        // stays with the buffer, so a reused buffer pays this once.
        template<typename T, typename F>
        XBUFFER_DETAIL_INLINE bool build(F&& f, size_type expected_growth = 0) {
            using R = std::invoke_result_t<F&, T&>;
            static_assert(std::is_void_v<R>,
                "build(f): f must return void (a value made inside may point into the payload; "
                "use read(f) to compute a value)");
            // Each message of a stream: the root key is T's and a bare scope
            // may open (no block, so no end of lineage either).
            ScopeEntry<T> entry;
            if (expected_growth == 0 && this->pin_bare_free() && this->template root_is<T>()) [[likely]] {
                entry = {&reset_same_root<T, false>(), nullptr};
                this->pin_open_bare();
            } else {
                entry = build_enter<T>(expected_growth);
                if (!entry.root) return build_again<T>(f);
            }
            PinScope scope(*this, entry.ctl, entry.ctl == nullptr);
            record_error(detail::run_fail_soft([&] { f(*entry.root); }));
            if (scope.close()) [[likely]] return true;
            return build_again<T>(f);
        }

    private:
        // A reset<T>() for the cold paths below, out of line.
        template<typename T>
        XBUFFER_DETAIL_NOINLINE T& reset_cold() {
            return reset<T>();
        }
        // build's entry after reset<T>(): a bare scope when one may open and
        // no growth is asked, otherwise edit's (a lineage with a block or an
        // open scope counts the scope on it). The fresh root, or null with
        // nothing entered.
        template<typename T>
        XBUFFER_DETAIL_NOINLINE ScopeEntry<T> build_enter(size_type expected_growth) {
            T* fresh = &reset_cold<T>();
            if (expected_growth == 0 && this->pin_bare_free()) {
                this->pin_open_bare();
                return {fresh, nullptr};
            }
            return edit_enter<T>(expected_growth);
        }
        // A failure a larger reservation can cure: the scope could not move
        // the payload, and the buffer can still grow.
        bool build_outgrew() const noexcept {
            const XErrc e = error();
            if (e != XErrc::out_of_storage && e != XErrc::borrowed) return false;
            return !this->pinned() && !this->address_stable() && reservation_limit() < maximum_capacity();
        }
        // build's later attempts (at most 16) while a larger reservation can
        // cure the failure: a reservation of at least twice the size
        // reached, then build's entry and f again (its one other copy).
        template<typename T, typename F>
        XBUFFER_DETAIL_NOINLINE bool build_again(F& f) {
            for (int attempt = 0; attempt < 16 && build_outgrew(); ++attempt) {
                const size_type limit = reservation_limit();
                const size_type reached = arena() ? static_cast<size_type>(arena()->used_end) : 0;
                (void)reset_cold<T>();
                const size_type target = std::min<size_type>(std::max(limit, reached) * 2u, maximum_capacity());
                const size_type used = arena() ? static_cast<size_type>(arena()->used_end) : 0;
                if (target <= used || make_room(target - used) != XErrc::ok || reservation_limit() <= limit) {
                    record_error(XErrc::out_of_storage);
                    return false;
                }
                const ScopeEntry<T> entry = build_enter<T>(0);
                if (!entry.root) continue;
                PinScope scope(*this, entry.ctl, entry.ctl == nullptr);
                record_error(detail::run_fail_soft([&] { f(*entry.root); }));
                if (scope.close()) return true;
            }
            return false;
        }

    public:

        // Read-only pin scope: returns f(const T& root). The result may not
        // be (or hold) a pointer, reference, string_view or span.
        template<typename T, typename F>
        decltype(auto) read(F&& f) {
            using R = std::invoke_result_t<F&, const T&>;
            static_assert(!proxy_detail::escapes<std::remove_cv_t<R>>::value && !std::is_reference_v<R>,
                "read(f): f may not return a pointer, reference, string_view or span "
                "(it would point into the payload after the scope)");
            const T& root_ref = root<T>();
            const bool bare = this->pin_bare_free();
            detail::XCtl* entered = nullptr;
            if (bare) [[likely]] this->pin_open_bare();
            else entered = read_enter();
            PinScope scope(*this, entered, bare);
            if constexpr (std::is_void_v<R>) {
                f(root_ref);
            } else {
                return R(f(root_ref));
            }
        }

    private:
        // read's scope on a lineage with a block, or nested in another
        // scope: counted on the block (null: not entered).
        XBUFFER_DETAIL_NOINLINE detail::XCtl* read_enter() noexcept {
            return pin_enter() ? control() : nullptr;
        }

    public:

        template<typename T>
        bool has_root() {
            if (this->root_named() && !matches_schema<T>()) return false;
            return detail::find_root<T>(*this) != nullptr;
        }

        template<typename T>
        T& unsafe_root() {
            T* ptr = detail::find_root<T>(*this);
            if (!ptr) {
                XBUFFER_THROW(XException(XErrc::no_root, "unsafe_root<T>(): no root object in buffer"));
            }
            return *ptr;
        }

        template<typename T>
        bool unsafe_has_root() {
            return detail::find_root<T>(*this) != nullptr;
        }

        template<typename T>
        XArenaAllocator<T> allocator() {
            static_assert(detail::member_types_explained_v<T> && is_byte_copy_safe_v<T>,
                "Type is not byte-copy safe.");
            return XArenaAllocator<T>(this->arena());
        }

        // The binding is T's: a root of a type with a schema name was made or
        // loaded, and the image header holds T's fingerprint.
        template <typename T>
        bool matches_schema() const {
            if (!this->root_named()) return false;
            if constexpr (!has_schema_name_v<T>) {
                return false;
            } else {
                return holds_fingerprint<T>();
            }
        }

        std::span<const std::byte> bytes() const noexcept {
            auto* base = reinterpret_cast<const std::byte*>(this->get_address());
            return std::span<const std::byte>(base, this->get_size());
        }

        // Serialize with normalized transport semantics: preserve the live object graph,
        // but compact away spare tail capacity before emitting bytes.
        std::string save() {
            this->refuse_pinned_emit("save()");
            this->shrink_to_fit();
            const char* base = static_cast<const char*>(this->get_address());
            std::size_t exact_size = this->get_size();
            return exact_size == 0 ? std::string{} : std::string(base, exact_size);
        }

        template <typename T>
        void save_verified_into(std::string& out, XSaveOptions options = {}) {
            this->refuse_pinned_emit("save_verified<T>()", &out, options.scoped_checkpoint);
            if (refuse_failed_emit(out)) return;
            detail::VerifiedPathsAccess::save_into<T>(*this, out, options);
        }

        /// Non-throwing save_verified_into (safe in -fno-exceptions builds).
        template <typename T>
        XStatus try_save_verified_into(std::string& out, XSaveOptions options = {}) {
            return detail::try_v([&]() -> detail::vstatus {
                XBUFFER_VTRY(this->refuse_pinned_emit_v("save_verified<T>()", &out, options.scoped_checkpoint));
                XBUFFER_VTRY(refuse_failed_emit_v(out));
                return detail::VerifiedPathsAccess::save_into_v<T>(*this, out, options);
            });
        }

        /// Non-throwing save_verified (safe in -fno-exceptions builds).
        template <typename T>
        XResult<std::string> try_save_verified(XSaveOptions options = {}) {
            std::string out;
            return detail::try_v_into(out, [&]() -> detail::vstatus {
                XBUFFER_VTRY(this->refuse_pinned_emit_v("save_verified<T>()", &out, options.scoped_checkpoint));
                XBUFFER_VTRY(refuse_failed_emit_v(out));
                return detail::VerifiedPathsAccess::save_into_v<T>(*this, out, options);
            });
        }

        // Compacted wire written by direct traversal: preorder blocks, strings
        // of at most 10 bytes inline, no holes, and capacity == size except
        // for the bounded slack of XCompactOptions (slack_div = 0: the
        // canonical wire, the smallest one). Same checks as
        // save_verified; the source is not changed. A valid wire: every
        // receiver accepts it.
        template <typename T>
        XBUFFER_DETAIL_INLINE void save_compact_into(std::string& out, XCompactOptions options = {}) {
            if (refuse_failed_emit(out)) return;
            if (detail::VerifiedPathsAccess::try_save_compact_into<T>(*this, out, options.slack_div)) [[likely]]
                return;
            save_compact_into_checked<T>(out, options);
        }

        /// Non-throwing save_compact_into (safe in -fno-exceptions builds).
        template <typename T>
        XStatus try_save_compact_into(std::string& out, XCompactOptions options = {}) {
            return detail::try_v([&]() -> detail::vstatus {
                XBUFFER_VTRY(refuse_failed_emit_v(out));
                if (detail::VerifiedPathsAccess::try_save_compact_into<T>(*this, out, options.slack_div)) [[likely]]
                    return detail::vok();
                return save_compact_into_checked_v<T>(out, options);
            });
        }

        // Composes a wire from parts: writes the wire save_compact_into would
        // write after `*a.target = *a.source` for every assignment (all
        // sources read as they were), without changing this buffer or any
        // source. Targets are distinct, non-overlapping member subobjects of
        // this buffer's root (not inside a container); their implicit
        // padding is written as zero. Throws XException on a bad target, a
        // missing source or target, or past the wire limit; out is then
        // empty. With XBUFFER_SAVE_SELF_CHECK (part of XBUFFER_HARDENED) it
        // also refuses an output that meets an input, leaving it untouched,
        // and reads the inputs before it grows the output.
        template <typename T, typename A0, typename... A>
        void save_compact_into(std::string& out, XCompactOptions options, const XAssign<A0>& first,
                               const XAssign<A>&... rest) {
            if constexpr (detail::save_self_check) {
                XBUFFER_VREQUIRE(save_compact_at_checked_v<false, T>(out, 0, options, first, rest...));
            } else {
                if (refuse_failed_emit(out)) return;
                XBUFFER_VREQUIRE(save_composed_into_checked_v<T>(out, options, first, rest...));
            }
        }

        /// Non-throwing composed save_compact_into (safe in -fno-exceptions builds).
        template <typename T, typename A0, typename... A>
        XStatus try_save_compact_into(std::string& out, XCompactOptions options, const XAssign<A0>& first,
                                      const XAssign<A>&... rest) {
            return detail::try_v([&]() -> detail::vstatus {
                if constexpr (detail::save_self_check) {
                    return save_compact_at_checked_v<false, T>(out, 0, options, first, rest...);
                } else {
                    XBUFFER_VTRY(refuse_failed_emit_v(out));
                    return save_composed_into_checked_v<T>(out, options, first, rest...);
                }
            });
        }

        /// Writes the compact wire save_compact_into would write (after the
        /// assignments, if any, as the composing form) into caller storage
        /// and returns its size. A wire larger than `out` leaves the whole
        /// span untouched and returns the size it needs; an empty span asks
        /// for the size. An output that meets this buffer or an input is
        /// refused (invalid_state), untouched. Experimental (USER_GUIDE
        /// section 9).
        template <typename T, typename... M>
        [[nodiscard]] std::size_t save_compact_into(std::span<char> out, XCompactOptions options = {},
                                                    const XAssign<M>&... assigns) {
            std::size_t size = 0;
            XBUFFER_VREQUIRE(save_compact_span_checked_v<T>(out, options, size, assigns...));
            return size;
        }

        /// Non-throwing span save_compact_into (safe in -fno-exceptions builds).
        template <typename T, typename... M>
        [[nodiscard]] XResult<std::size_t> try_save_compact_into(std::span<char> out, XCompactOptions options = {},
                                                                 const XAssign<M>&... assigns) {
            std::size_t size = 0;
            return detail::try_v_into(size, [&]() -> detail::vstatus {
                return save_compact_span_checked_v<T>(out, options, size, assigns...);
            });
        }

        /// Writes the compact wire save_compact_into would write (after the
        /// assignments, if any) at `offset` of `out`, after the bytes the
        /// caller already has there (offset == out.size() appends), and
        /// returns its size; out ends with the wire. An offset past the end
        /// or an output that meets this buffer or an input leaves out
        /// untouched; any other failure leaves out cut to `offset`, so no
        /// partial wire follows the kept bytes. The inputs are read before
        /// out grows. Experimental (USER_GUIDE section 9).
        template <typename T, typename... M>
        [[nodiscard]] std::size_t save_compact_at(std::string& out, std::size_t offset, XCompactOptions options = {},
                                                  const XAssign<M>&... assigns) {
            XBUFFER_VREQUIRE(save_compact_at_checked_v<true, T>(out, offset, options, assigns...));
            return out.size() - offset;
        }

        /// Non-throwing save_compact_at (safe in -fno-exceptions builds).
        template <typename T, typename... M>
        [[nodiscard]] XResult<std::size_t> try_save_compact_at(std::string& out, std::size_t offset,
                                                               XCompactOptions options = {},
                                                               const XAssign<M>&... assigns) {
            std::size_t size = 0;
            return detail::try_v_into(size, [&]() -> detail::vstatus {
                XBUFFER_VTRY(save_compact_at_checked_v<true, T>(out, offset, options, assigns...));
                size = out.size() - offset;
                return detail::vok();
            });
        }

        template <typename T>
        std::string save_compact(XCompactOptions options = {}) {
            std::string out;
            save_compact_into<T>(out, options);
            return out;
        }

        /// Non-throwing save_compact (safe in -fno-exceptions builds).
        template <typename T>
        XResult<std::string> try_save_compact(XCompactOptions options = {}) {
            std::string out;
            return detail::try_v_into(out, [&]() -> detail::vstatus {
                XBUFFER_VTRY(refuse_failed_emit_v(out));
                if (detail::VerifiedPathsAccess::try_save_compact_into<T>(*this, out, options.slack_div)) [[likely]]
                    return detail::vok();
                return save_compact_into_checked_v<T>(out, options);
            });
        }

        // If a host allocation failure (or an unverified load) left the free
        // state incomplete, recompute it exactly from the live graph.
        template <typename T>
        void ensure_hole_table(const T& root) {
            XBUFFER_VREQUIRE(ensure_hole_table_v(root));
        }

        template <typename T>
        detail::vstatus ensure_hole_table_v(const T& root) {
            if (this->free_table_complete()) return detail::vok();
            std::vector<WireHole> holes;
            XBUFFER_VTRY(detail::verify_structural_wire_graph(root, *this, default_memory_resource(),
                                                              nullptr, 0, false, &holes));
            return this->replace_free_blocks_v(holes);
        }

        // The wire header of this image as T's: the image's own header with
        // T's fingerprint.
        template <typename T>
        XWireHeader image_wire_header() const {
            // The used extent: used_end, at least the header, at most the
            // logical length.
            const auto* sm = this->arena();
            const auto used = std::min<std::uint64_t>(
                std::max<std::uint64_t>(sm->used_end, sizeof(arena_header)), this->get_size());
            return detail::make_wire_header<T>(used, sm->free_dir, sm->free_bytes);
        }

        template <typename T>
        XBUFFER_DETAIL_INLINE std::string save_verified(XSaveOptions options = {}) {
            static_assert(::xbuffer::detail::explain_wire_admission<std::remove_cvref_t<T>>(),
                "save_verified<T>() requires an admitted fixed-schema wire type.");
#ifdef XBUFFER_REJECT_IMPLICIT_PADDING
            static_assert(!has_implicit_padding_v<T>,
                "XBUFFER_REJECT_IMPLICIT_PADDING: the wire type has implicit padding (threat model T5/P3)");
#endif
            this->refuse_pinned_emit("save_verified<T>()", nullptr, options.scoped_checkpoint);
            if (!this->emit_failed() && this->template root_is<T>() && this->send_flags_clear() &&
                !this->has_deferred_frees()) [[likely]] {
                const auto* image = static_cast<const char*>(this->get_address());
                const auto* arena = std::launder(reinterpret_cast<const arena_header*>(image));
                const std::size_t used = arena->used_end;
                constexpr std::size_t fast_max = std::size_t(1) << 20;
                bool direct = used < fast_max;
                if (direct) {
                    if (options.emission == XWireEmission::automatic) {
                        direct = arena->free_bytes < detail::wire_auto_compact_min_free;
                        if (direct && used >= detail::wire_spare_scan_min) {
                            if constexpr (detail::compact_direct_supported<T>()) {
                                if (detail::VerifiedPathsAccess::auto_compact<T>(*this)) [[unlikely]] direct = false;
                            }
                        }
                    } else if (options.emission == XWireEmission::free_runs) {
                        direct = arena->free_bytes < detail::wire_auto_compact_min_free;
                    } else if (options.emission == XWireEmission::zero_runs) {
                        direct = used < detail::wire_zero_scan_min_payload;
                    }
                }
                if (direct) [[likely]] {
                    if constexpr (detail::save_self_check) {
                        if (arena->magic != image_magic || used < root_at || used > this->get_size())
                            XBUFFER_THROW(XException(XErrc::invalid_payload_header,
                                                     "save_verified<T>(): payload header mismatch"));
                    }
                    return std::string(image, used);
                }
            }
            return save_verified_general<T>(options);
        }

        static XUntypedBuffer load_unverified(XByteView bytes,
                                       std::optional<MaximumCapacity> cap = std::nullopt) {
            const std::span<const std::byte> data = bytes;
            XUntypedBuffer xbuf = cap
                ? XUntypedBuffer(reinterpret_cast<const char*>(data.data()), data.size_bytes(), *cap)
                : XUntypedBuffer(reinterpret_cast<const char*>(data.data()), data.size_bytes());
            xbuf.typed_root_access_allowed_ = false;
            return xbuf;
        }

        static XUntypedBuffer load(XByteView data, std::optional<MaximumCapacity> cap = std::nullopt) {
            return load_unverified(data, cap);
        }

        template <typename T>
        static XUntypedBuffer load(XByteView data, std::optional<MaximumCapacity> cap = std::nullopt) {
            return load_verified<T>(data, cap);
        }

        // `upstream` gives the validation bitmaps of a payload above 32 KiB
        // (one block per call; a fresh context and bitmaps every call). It
        // must be non-null and outlive this synchronous call.
        template <typename T>
        static XUntypedBuffer load_verified(XByteView data,
                                     std::optional<MaximumCapacity> cap = std::nullopt,
                                     XMemoryResource* upstream = default_memory_resource()) {
            XUntypedBuffer xbuf;
            XBUFFER_VREQUIRE(xbuf.load_verified_v<T>(data, cap, upstream));
            return xbuf;
        }

        /// load_verified without exceptions: the buffer, or the code and
        /// message load_verified would have thrown. Admission and
        /// verification are exactly those of load_verified. Also available
        /// in builds without exceptions (-fno-exceptions, /EHs-c-).
        template <typename T>
        static XResult<XUntypedBuffer> try_load_verified(XByteView data,
                                                  std::optional<MaximumCapacity> cap = std::nullopt,
                                                  XMemoryResource* upstream = default_memory_resource()) {
            return detail::try_v_emplace<XUntypedBuffer>([&](XUntypedBuffer& xbuf) {
                return xbuf.load_verified_v<T>(data, cap, upstream);
            });
        }

        /// Verified load INTO this buffer, reusing its mapping, maximum
        /// capacity and owner registration (no new reservation, pool round
        /// trip or registry entry). Admission and verification are exactly
        /// those of load_verified<T>(wire, this buffer's MaximumCapacity).
        /// Every root reference, element pointer and borrowed span into the
        /// previous content is invalidated; proxies re-resolve. On any
        /// failure the exception propagates and the buffer is left empty and
        /// without typed root access (root<T>() throws) until a later
        /// successful reload_verified or reset<T>(). Committed pages are kept
        /// (see reclaim_tail_pages()).
        /// Validation scratch for payloads above 32 KiB is retained by this
        /// buffer (released with it or by release_reload_scratch()), so a
        /// reload loop does not allocate host memory per message; smaller
        /// payloads need none. A non-null `upstream` gives that scratch
        /// instead, one block per call.
        template <typename T>
        void reload_verified(XByteView data, XMemoryResource* upstream = nullptr) {
            XBUFFER_VREQUIRE(reload_into<T>(data, upstream));
        }

        /// reload_verified without exceptions: ok, or the code and message
        /// reload_verified would have thrown. The buffer is left exactly as
        /// reload_verified leaves it (empty, without typed root access, after
        /// a failure).
        template <typename T>
        XStatus try_reload_verified(XByteView data, XMemoryResource* upstream = nullptr) {
            return detail::try_v([&] { return reload_into<T>(data, upstream); });
        }

        /// Returns the retained reload scratch words to the host allocator.
        void release_reload_scratch() noexcept {
            // An open direct reload keeps its tables until it finishes.
            if (reload_scratch_) reload_scratch_->release(!direct_reload_open_);
        }

    private:
        template <typename T>
        XBUFFER_DETAIL_NOINLINE std::string save_verified_general(XSaveOptions options) {
            {
                std::string refused;
                if (refuse_failed_emit(refused)) return refused;
            }
            require_typed_root_access("save_verified<T>(): unverified payload cannot be relabeled as verified");
            require_schema_match<T>("save_verified<T>(): schema mismatch for requested root type");
            auto* root_ptr = detail::find_root<T>(*this);
            if (!root_ptr) {
                XBUFFER_THROW(XException(XErrc::no_root, "save_verified<T>(): no root object of requested type"));
            }
            // A scope holds retired blocks (scoped_checkpoint): the image as
            // the scope will leave it; the source is not changed.
            if (this->has_deferred_frees()) [[unlikely]] {
                std::string out;
                XBUFFER_VREQUIRE(detail::VerifiedPathsAccess::save_quarantined_into_v<T>(*this, out, options));
                return out;
            }
            // A large zero-run save writes a staged string of the stored size.
            if (options.emission == XWireEmission::zero_runs &&
                this->arena()->used_end >= detail::wire_zero_scan_min_payload) {
                std::string out;
                XBUFFER_VREQUIRE(detail::VerifiedPathsAccess::save_zero_into_v<T>(*this, out, false));
                return out;
            }
            ensure_hole_table(*root_ptr);
            const char* base = static_cast<const char*>(this->get_address());
            const auto header = image_wire_header<T>();
            if (options.emission == XWireEmission::automatic) {
                // The free bytes alone, or the whole choice (watched heads,
                // the root's own spare from wire_spare_scan_min used bytes).
                if constexpr (detail::compact_direct_supported<T>())
                    if (detail::wire_prefers_compact(header.used_bytes, header.free_bytes) ||
                        ((spare_watched() || header.used_bytes >= detail::wire_spare_scan_min) &&
                         detail::VerifiedPathsAccess::auto_compact<T>(*this)))
                        return save_compact<T>();
                options.emission = XWireEmission::free_runs;
            }
            detail::WireGaps gaps;
            if (options.emission == XWireEmission::free_runs) gaps = detail::wire_free_runs(*this, header.used_bytes);
            const auto output_size = options.emission == XWireEmission::zero_runs
                ? std::size_t(header.used_bytes)
                : detail::wire_free_run_size(header.used_bytes, gaps);
            std::string out;
            if (output_size > out.max_size())
                XBUFFER_THROW(std::length_error("save_verified<T>(): output size exceeds string limit"));
#if defined(__cpp_lib_string_resize_and_overwrite) && __cpp_lib_string_resize_and_overwrite >= 202110L
            out.resize_and_overwrite(output_size, [&](char* output, std::size_t) noexcept {
                return detail::write_wire(output, header, base, options.emission, gaps);
            });
#else
            detail::write_wire_string_cxx20(out, output_size, header, base, options.emission, gaps);
#endif
            return out;
        }

        // save_compact_into past its reused-output path: the full checks,
        // then the general writer (measure, reserve, write).
        template <typename T>
        XBUFFER_DETAIL_NOINLINE void save_compact_into_checked(std::string& out, XCompactOptions options) {
            XBUFFER_VREQUIRE(save_compact_into_checked_v<T>(out, options));
        }

        template <typename T>
        XBUFFER_DETAIL_NOINLINE detail::vstatus save_compact_into_checked_v(std::string& out, XCompactOptions options) {
            XBUFFER_VTRY(require_typed_root_access_v("save_compact<T>(): unverified payload cannot be relabeled as verified"));
            XBUFFER_VTRY(require_schema_match_v<T>("save_compact<T>(): schema mismatch for requested root type"));
            if (!detail::find_root<T>(*this))
                XBUFFER_VFAIL(XException, XErrc::no_root, "save_compact<T>(): no root object of requested type");
            return detail::VerifiedPathsAccess::save_compact_into_v<T>(*this, out, options);
        }

        // The typed-root checks of save_compact<T>(), past the fast test.
        template <typename T>
        XBUFFER_DETAIL_INLINE detail::vstatus compact_root_v() {
            if (this->template root_is<T>()) [[likely]] return detail::vok();
            XBUFFER_VTRY(require_typed_root_access_v("save_compact<T>(): unverified payload cannot be relabeled as verified"));
            XBUFFER_VTRY(require_schema_match_v<T>("save_compact<T>(): schema mismatch for requested root type"));
            if (!detail::find_root<T>(*this))
                XBUFFER_VFAIL(XException, XErrc::no_root, "save_compact<T>(): no root object of requested type");
            return detail::vok();
        }

        // The recorded failure, without touching any output.
        XBUFFER_DETAIL_NOINLINE detail::vstatus recorded_emit_failure_v() {
            std::string discard;
            return refuse_failed_emit_v(discard);
        }

        template <typename T, typename... M>
        XBUFFER_DETAIL_NOINLINE detail::vstatus save_compact_span_checked_v(std::span<char> out, XCompactOptions options,
                                                                            std::size_t& size, const XAssign<M>&... assigns) {
            if (this->emit_failed()) [[unlikely]] return recorded_emit_failure_v();
            XBUFFER_VTRY(compact_root_v<T>());
            return detail::VerifiedPathsAccess::save_compact_span_v<T>(*this, sizeof(*this), out, options, size, assigns...);
        }

        // At: save_compact_at (its messages); else the composing
        // save_compact_into of self-check builds (offset 0).
        template <bool At, typename T, typename... M>
        XBUFFER_DETAIL_NOINLINE detail::vstatus save_compact_at_checked_v(std::string& out, std::size_t offset,
                                                                          XCompactOptions options,
                                                                          const XAssign<M>&... assigns) {
            if (offset > out.size())
                XBUFFER_VFAIL(XException, XErrc::invalid_argument, "save_compact_at: offset past the end of the string");
            XBUFFER_VTRY(detail::VerifiedPathsAccess::compact_output_disjoint_v<At>(*this, sizeof(*this), out, assigns...));
            XBUFFER_ROLLBACK_BEGIN
                if (this->emit_failed()) [[unlikely]] XBUFFER_VTRY(recorded_emit_failure_v());
                XBUFFER_VTRY(compact_root_v<T>());
                XBUFFER_VTRY(detail::VerifiedPathsAccess::save_compact_at_v<At, T>(*this, out, offset, options, assigns...));
            XBUFFER_ROLLBACK_END(out.resize(offset))
            return detail::vok();
        }

        template <typename T, typename A0, typename... A>
        XBUFFER_DETAIL_NOINLINE detail::vstatus save_composed_into_checked_v(
            std::string& out, XCompactOptions options, const XAssign<A0>& first, const XAssign<A>&... rest) {
            XBUFFER_ROLLBACK_BEGIN
                XBUFFER_VTRY(require_typed_root_access_v("save_compact<T>(): unverified payload cannot be relabeled as verified"));
                XBUFFER_VTRY(require_schema_match_v<T>("save_compact<T>(): schema mismatch for requested root type"));
                if (!detail::find_root<T>(*this))
                    XBUFFER_VFAIL(XException, XErrc::no_root, "save_compact<T>(): no root object of requested type");
            XBUFFER_ROLLBACK_END(out.clear())
            return detail::VerifiedPathsAccess::save_composed_into_v<T>(*this, out, options, first, rest...);
        }

        // upstream == nullptr: this buffer's own reload scratch. The small
        // image's in-place path is always inline at the caller (a receive
        // loop); any other wire takes reload_into_general. `fresh`: the
        // XReceiver's capacity (empty for the low-level entries), used only
        // by the general path when this buffer has no storage.
        template <typename T, typename... Fresh>
        XBUFFER_DETAIL_INLINE detail::vstatus reload_into(std::span<const std::byte> data,
                                                          XMemoryResource* upstream, const Fresh&... fresh) {
            constexpr const char* who = "reload_verified<T>()";
            const std::size_t size = data.size_bytes();
            if (admit_image<T>(data) && size <= small_reload_max && detail::small_reload_fast_path &&
                this->can_reload_image_in_place(size)) [[likely]] {
                // An image <= small_reload_max: the inline bitmaps suffice, so
                // neither upstream nor the retained scratch is touched.
                if (!this->reload_image_in_place(reinterpret_cast<const char*>(data.data()), size)) [[unlikely]]
                    return reload_storage_failed();
                XBUFFER_ROLLBACK_BEGIN
                    auto* root_ptr = detail::image_root<T>(*this);
                    XBUFFER_VTRY(detail::verify_loaded_image(*root_ptr, *this,
                                                             upstream ? upstream : detail::default_wire_upstream(),
                                                             nullptr, who));
                    publish_loaded_root<T>(root_ptr);
                XBUFFER_ROLLBACK_END(reset_arena(0))
                return detail::vok();
            }
            return reload_into_general<T>(data, upstream, fresh...);
        }
        // An XReceiver's reload: a buffer that has storage keeps its own
        // limit; one without storage takes reload_into_empty.
        template <typename T>
        XBUFFER_DETAIL_NOINLINE detail::vstatus reload_into_general(std::span<const std::byte> data,
                                                                    XMemoryResource* upstream,
                                                                    const MaximumCapacity& fresh) {
            if (this->data() == nullptr) [[unlikely]] return reload_into_empty<T>(data, upstream, fresh);
            return reload_into_general<T>(data, upstream);
        }
        // An XReceiver's reload into a buffer without storage (default
        // constructed or moved from): storage with the receiver's
        // MaximumCapacity (limit, growth policy, pool, storage kind), as the
        // receiver's load gives, then the existing path. On failure the
        // buffer is as before: without storage, its own growth policy (a
        // wire above the limit: capacity_exceeded).
        template <typename T>
        XBUFFER_DETAIL_COLD detail::vstatus reload_into_empty(std::span<const std::byte> data,
                                                              XMemoryResource* upstream,
                                                              const MaximumCapacity& fresh) {
            const XGrowPolicy own = this->growth_policy();
            XBUFFER_ROLLBACK_BEGIN
                XBUFFER_VTRY(this->create_receiver_storage(std::min<size_type>(data.size_bytes(), fresh.value),
                                                           fresh));
                XBUFFER_VTRY(reload_into_general<T>(data, upstream));
            XBUFFER_ROLLBACK_END(this->drop_receiver_storage(own))
            return detail::vok();
        }
        template <typename T>
        XBUFFER_DETAIL_NOINLINE detail::vstatus reload_into_general(std::span<const std::byte> data,
                                                                    XMemoryResource* upstream) {
            constexpr const char* who = "reload_verified<T>()";
            XBUFFER_ROLLBACK_BEGIN
                detail::WireValidationScratch* retained = nullptr;
                if (!upstream) {
                    if (!reload_scratch_) reload_scratch_ = std::make_unique<detail::WireValidationScratch>();
                    retained = reload_scratch_.get();
                    upstream = detail::default_wire_upstream();
                }
                XWireHeader header{};
                detail::WireLayout layout;
                XBUFFER_VTRY(admit_wire_header<T>(data, header, who, layout));
                XBUFFER_VTRY(reinit_from_wire({layout.stored, layout.extents, layout.extent_count}, header.used_bytes));
                XBUFFER_VTRY(finish_verified_load<T>(header.used_bytes, upstream, who, retained));
            XBUFFER_ROLLBACK_END(reset_arena(0))
            return detail::vok();
        }

        // load_verified into this default-constructed buffer.
        // Dense slot-sized images take the direct slot fast path + in-place
        // graph verification; everything else falls through to
        // load_verified_general.
        template <typename T>
        XBUFFER_DETAIL_INLINE detail::vstatus load_verified_v(std::span<const std::byte> data,
                                                              std::optional<MaximumCapacity> cap,
                                                              XMemoryResource* upstream) {
            constexpr const char* who = "load_verified<T>()";
            if (!upstream) [[unlikely]]
                XBUFFER_VFAIL_STD(std::invalid_argument, XErrc::invalid_argument, "validation scratch: null upstream");
            const std::size_t size = data.size_bytes();
            const auto capacity = cap ? *cap : MaximumCapacity{DEFAULT_MAXIMUM_CAPACITY};
            if (admit_image<T>(data) && size <= capacity.value && capacity.value <= MAX_PAYLOAD &&
                capacity.growth == XGrowPolicy::Explicit && !capacity.pool.enabled() &&
                capacity.storage != XStorage::Pinned && detail::SlotGeometry::enabled &&
                size <= SLOT_MAX) [[likely]] {
                const bool movable = capacity.value > detail::SlotGeometry::max_payload;
                const std::size_t cls = detail::SlotGeometry::class_for(movable ? size : capacity.value);
                if (!this->init_slot_image_direct(cls, capacity.value, movable,
                                                  reinterpret_cast<const char*>(data.data()), size)) [[unlikely]] {
                    XBUFFER_VFAIL(XBadAlloc, XErrc::out_of_storage, detail::arena_failure_message);
                }
                auto* root_ptr = detail::image_root<T>(*this);
                XBUFFER_VTRY(detail::verify_loaded_image(*root_ptr, *this, upstream, nullptr, who));
                publish_loaded_root<T>(root_ptr);
                return detail::vok();
            }
            return load_verified_general<T>(data, cap, upstream);
        }

        template <typename T>
        XBUFFER_DETAIL_NOINLINE detail::vstatus load_verified_general(std::span<const std::byte> data,
                                                                      std::optional<MaximumCapacity> cap,
                                                                      XMemoryResource* upstream) {
            constexpr const char* who = "load_verified<T>()";
            XWireHeader header{};
            detail::WireLayout layout;
            XBUFFER_VTRY(admit_wire_header<T>(data, header, who, layout));
            const auto used = static_cast<std::size_t>(header.used_bytes);
            // M1: without an explicit limit a wire may claim at most the
            // default maximum; a sparse wire of a few hundred bytes could
            // otherwise make the receiver reserve up to MAX_PAYLOAD.
            const auto capacity = cap ? *cap : MaximumCapacity{DEFAULT_MAXIMUM_CAPACITY};
            XBUFFER_VTRY(detail::require_wire_within_capacity(used, capacity.value, cap.has_value(),
                                                              "load_verified<T>()"));
            XBUFFER_VTRY(init_wire_v(WirePayload{layout.stored, layout.extents, layout.extent_count}, used, capacity));
            return finish_verified_load<T>(used, upstream, who);
        }

        detail::WireValidationScratch& retained_reload_scratch() {
            if (!reload_scratch_) reload_scratch_ = std::make_unique<detail::WireValidationScratch>();
            return *reload_scratch_;
        }

        std::unique_ptr<detail::WireValidationScratch> reload_scratch_;
        // direct_reload_open_ is in XBufferCore's padding (see there).
        template <typename> friend class XBuffer;
        template <typename> friend class VerifiedReloadToken;
        friend class XCompactor;
        friend struct detail::DeltaAccess;
        friend struct detail::ReceiverAccess;

    public:
        // ---- Delta sync (xbuffer_delta.hpp, docs/DELTA_SYNC.md) ----------
        /// Writes into `out` a delta that turns the state `baseline` records
        /// (what one receiver holds) into this buffer's current state, and
        /// advances `baseline` to it. Only payload bytes that differ are sent
        /// (the free blocks travel as the image bytes they are); an empty
        /// baseline gives a key delta, which a receiver applies to any
        /// buffer. When nothing changed, `out` is left empty and the version
        /// does not advance (send nothing). The buffer is not changed
        /// (beyond an incomplete free table being recomputed, as
        /// save_verified does).
        template <typename T>
        XDeltaStats save_delta_into(std::string& out, XDeltaBaseline& baseline, XDeltaOptions options = {});
        /// The same into the caller's memory `out`: returns the delta's size
        /// (0: nothing changed, send nothing). A delta larger than `out` is
        /// not written: its size is returned and `baseline` keeps it, and
        /// its next save_delta_into (into memory at least that large, or a
        /// string) writes it first. A recorded buffer failure leaves the
        /// queued delta available for retry after clear_error().
        template <typename T>
        std::size_t save_delta_into(std::span<char> out, XDeltaBaseline& baseline, XDeltaOptions options = {});
        template <typename T>
        std::string save_delta(XDeltaBaseline& baseline, XDeltaOptions options = {});
        /// Non-throwing delta emission (safe in -fno-exceptions builds).
        template <typename T>
        XResult<XDeltaStats> try_save_delta_into(std::string& out, XDeltaBaseline& baseline, XDeltaOptions options = {});
        template <typename T>
        XResult<std::size_t> try_save_delta_into(std::span<char> out, XDeltaBaseline& baseline, XDeltaOptions options = {});
        template <typename T>
        XResult<std::string> try_save_delta(XDeltaBaseline& baseline, XDeltaOptions options = {});
    private:
        // save_delta_into(std::string&) past its short path.
        template <typename T>
        XDeltaStats save_delta_into_general(std::string& out, XDeltaBaseline& baseline, XDeltaOptions options);
        template <typename T>
        detail::vstatus save_delta_into_general_v(std::string& out, XDeltaBaseline& baseline, XDeltaOptions options,
                                                  XDeltaStats& out_stats);
    public:
        /// For deltas with XDeltaOptions::touched_only: records that `value`
        /// (an object in this buffer's payload) may have changed, with
        /// everything it reaches (the blocks of its strings and containers,
        /// nested). Call it after the change: a container that moved to a new
        /// block is marked where it is now (the block it left becomes a
        /// hole, which the delta finds by itself).
        template <typename T>
        void touch(const T& value) noexcept;
        /// The same for the payload bytes [p, p + bytes) alone.
        void touch(const void* p, std::size_t bytes) noexcept;
        /// Assigns `value` to `field` (an object in this buffer's payload)
        /// only when they differ (field == value is false), then touches the
        /// field (a scalar: only its bytes that changed); returns whether it
        /// assigned. Touches then name exactly what changed, which is what a
        /// delta from an XDeltaRecord::touches baseline sends.
        template <typename T, typename V>
        bool touch_set(T& field, const V& value);
        /// Experimental: ends delta tracking of this buffer. Its touch log
        /// (kept once a touched_only delta from it paired with a baseline)
        /// and the log's memory go, so touch(), touch_set(), XIdIndex's own
        /// touches and the allocator's writes record nothing again (one null
        /// check each), as in a buffer that never sent a delta. For a buffer
        /// that sent deltas and will not again, such as a replica's handed to
        /// a new primary. A delta from it later is one after a lost touch: a
        /// baseline that paired before compares everything (an
        /// XDeltaRecord::touches one sends a key delta), and the next pairing
        /// starts a new log. The content and every baseline stay valid. Cold;
        /// repeatable.
        void stop_delta_tracking() noexcept;

        /// Applies a delta of save_delta_into to this buffer, which holds the
        /// state `cursor` records (any buffer for a key delta). The patched
        /// payload is verified exactly as load_verified<T> verifies a wire;
        /// on success this buffer holds the sender's payload byte for byte
        /// and `cursor` advances. A rejected non-key delta leaves the buffer
        /// and `cursor` exactly as they were; a key delta rejected after its
        /// header checks leaves the buffer empty (as a failed
        /// reload_verified) and `cursor` cleared.
        /// Either way the receiver asks the sender for a key delta
        /// (XDeltaBaseline::reset). Element pointers into the previous
        /// content are invalidated (the root keeps its address while the
        /// root offset and the storage stay; proxies re-resolve).
        template <typename T>
        void apply_delta_verified(XByteView delta, XDeltaCursor& cursor);
        /// apply_delta_verified without exceptions: ok, or the code and
        /// message it would have thrown (same buffer and cursor state).
        template <typename T>
        XStatus try_apply_delta_verified(XByteView delta, XDeltaCursor& cursor);

    private:

    public:
        /// Direct receive into this buffer: reload_verified<T>() without the
        /// library copy. The transport writes the wire into the token's
        /// spans: the image (its 40-byte header as on the wire, then the
        /// image bytes, densely or each extent at its offset with gaps
        /// untouched) and, for a sparse wire, the extent table. It calls
        /// complete() with the byte counts it wrote (the image's counts the
        /// gaps), then finish(). `used_bytes` and `extents` are the header's
        /// used_bytes and extent_count. Admission, verification, rejection
        /// and the result are exactly those of reload_verified<T>() on the
        /// same wire; a length that disagrees with the header, an incomplete
        /// transfer, or a token dropped before finish() rejects. From begin
        /// until finish() succeeds the buffer has no typed root access, and
        /// after any failure it is left empty as after a failed reload.
        /// The buffer must not be used, moved or destroyed while the token is
        /// open; one token per buffer at a time. No host allocation per
        /// message once the retained scratch has grown (sparse wires excepted).
        template <typename T>
        VerifiedReloadToken<T> begin_verified_reload(std::size_t used_bytes, std::size_t extents = 0) {
            std::byte* table = nullptr;
            std::size_t clean_from = 0;
            XBUFFER_VREQUIRE(begin_verified_reload_v<T>(used_bytes, extents, table, clean_from));
            return VerifiedReloadToken<T>(*this, table, used_bytes, extents, clean_from);
        }

        /// begin_verified_reload without exceptions: the token, or the code
        /// and message begin_verified_reload would have thrown.
        template <typename T>
        XResult<VerifiedReloadToken<T>> try_begin_verified_reload(std::size_t used_bytes, std::size_t extents = 0) {
            std::byte* table = nullptr;
            std::size_t clean_from = 0;
            XStatus status = detail::try_v([&] {
                return begin_verified_reload_v<T>(used_bytes, extents, table, clean_from);
            });
            if (!status) return std::move(status).error();
            return XResult<VerifiedReloadToken<T>>(
                VerifiedReloadToken<T>(*this, table, used_bytes, extents, clean_from));
        }

    private:
        template <typename T>
        detail::vstatus begin_verified_reload_v(std::size_t used_bytes, std::size_t extents,
                                                std::byte*& table, std::size_t& clean_from) {
            static_assert(::xbuffer::detail::explain_wire_admission<std::remove_cvref_t<T>>(),
                "begin_verified_reload<T>() requires an admitted fixed-schema wire type.");
            if (direct_reload_open_)
                XBUFFER_VFAIL(XException, XErrc::invalid_state,
                              "begin_verified_reload<T>(): a direct reload is already open");
            XBUFFER_ROLLBACK_BEGIN
                // Extents are disjoint, non-empty 8-byte multiples inside the
                // image, so larger counts never verify; they are refused
                // before the table is sized.
                if (extents > used_bytes / 8u)
                    XBUFFER_VFAIL(XException, XErrc::size_mismatch, "reload_verified<T>(): used size mismatch");
                XBUFFER_VTRY(reinit_for_overwrite(used_bytes, clean_from));
                table = retained_reload_scratch().tables(extents * 8u + 8u);
                direct_reload_open_ = true;
            XBUFFER_ROLLBACK_END(reset_arena(0))
            return detail::vok();
        }

    public:

        /// Empties this buffer and constructs a fresh root of type T in it,
        /// reusing the mapping and owner registration; equivalent to
        /// `*this = create<T>(get_size(), this buffer's MaximumCapacity)`.
        /// Invalidates references into the previous content like
        /// reload_verified.
        template <typename T>
        XBUFFER_DETAIL_INLINE T& reset() {
            // The same root type again (each message of a stream): the root
            // key and the fingerprint already are what make<T>() would write.
            if (this->template root_is<T>()) [[likely]] return reset_same_root<T, true>();
            return reset_general<T>();
        }

    private:
        // reset<T>() of a buffer whose root key is T's: an empty root in
        // place of the old one (XBufferCore::reset_keeping_root). Without
        // MayHaveBlock the caller knows the lineage has no block.
        template<typename T, bool MayHaveBlock>
        XBUFFER_DETAIL_INLINE T& reset_same_root() {
            using U = std::remove_cv_t<T>;
            using S = detail::root_storage_t<U>;
            char* const raw = this->template reset_keeping_root<MayHaveBlock>(
                arena_header::block_size(static_cast<std::uint32_t>(sizeof(S))));
            if constexpr (std::is_nothrow_constructible_v<S, fixed_detail::allocator_ref>) {
                return *detail::construct_root_at<U>(*this, raw);
            } else {
                U* result = nullptr;
                XBUFFER_TRY {
                    result = detail::construct_root_at<U>(*this, raw);
                } XBUFFER_CATCH(...) {
                    this->forget_root();
                    XBUFFER_RETHROW;
                }
                return *result;
            }
        }
        template<typename T>
        XBUFFER_DETAIL_NOINLINE T& reset_general() {
            reset_arena(this->get_size());
            if (!this->arena()) XBUFFER_THROW(XException(XErrc::invalid_state, "reset<T>(): buffer has no arena"));
            return *this->template make_inline<T>();
        }

    public:

        /// An independent copy of this buffer in the same process: one copy of
        /// the used payload into a new owner with this buffer's size, maximum
        /// capacity, growth policy and pool. The exact free table, typed root
        /// access and the root/schema binding come along, so the copy behaves
        /// like this buffer would (same allocations, same save_verified bytes);
        /// nothing goes through a wire and nothing is verified. Throws
        /// XException when this buffer has no arena and XBadAlloc when the new
        /// owner cannot be created; this buffer is never modified.
        XUntypedBuffer clone() const {
            this->refuse_pinned_emit("clone()");
            const auto* sm = this->arena();
            if (!sm) XBUFFER_THROW(XException(XErrc::invalid_state, "clone(): buffer has no arena"));
            XUntypedBuffer out(reinterpret_cast<const char*>(sm), static_cast<std::size_t>(sm->used_end),
                        this->clone_capacity());
            out.copy_clone_state(*this);
            return out;
        }

        /// The same copy into an existing buffer, reusing its mapping, address,
        /// owner registration, maximum capacity and growth policy (like
        /// reload_verified); dst's size becomes this buffer's size, at most
        /// dst's maximum capacity. Every reference into dst's previous content is
        /// invalidated and dst.epoch() advances. Throws XException when dst is
        /// this buffer (nothing is changed) and XBadAlloc when this buffer's
        /// used bytes exceed dst's maximum capacity; on any failure other than
        /// the self copy dst is left an empty arena without a root, as after a
        /// failed reload_verified.
        void clone_into(XUntypedBuffer& dst) const {
            this->refuse_pinned_emit("clone_into()");
            dst.clone_state_from(*this);
        }

        /// Non-throwing counterparts of clone() and clone_into() (safe without exceptions).
        XResult<XUntypedBuffer> try_clone() const {
            XUntypedBuffer out;
            return detail::try_v_into(out, [&]() -> detail::vstatus {
                XBUFFER_VTRY(this->refuse_pinned_emit_v("clone()"));
                const auto* sm = this->arena();
                if (!sm) XBUFFER_VFAIL(XException, XErrc::invalid_state, "clone(): buffer has no arena");
                XBUFFER_VTRY(out.init_bytes_v(reinterpret_cast<const char*>(sm),
                                              static_cast<std::size_t>(sm->used_end), this->clone_capacity()));
                out.copy_clone_state(*this);
                return detail::vok();
            });
        }

        XStatus try_clone_into(XUntypedBuffer& dst) const {
            return detail::try_v([&]() -> detail::vstatus {
                XBUFFER_VTRY(this->refuse_pinned_emit_v("clone_into()"));
                return dst.clone_state_from_v(*this);
            });
        }

        /// Experimental. try_clone() and try_clone_into() that may run inside
        /// a pin scope (edit, read, build) of a build with pin quarantine
        /// (XBUFFER_HARDENED): the copy is this buffer as the scope will leave
        /// it, the blocks the scope retired so far free in it (they stay
        /// untouched here until the scope closes). In other builds, or with
        /// no block held, they copy as try_clone() and try_clone_into(). The
        /// copy is independent of the scope. Every failure is returned.
        XResult<XUntypedBuffer> try_checkpoint() const {
            XUntypedBuffer out;
            return detail::try_v_into(out, [&]() -> detail::vstatus { return this->checkpoint_fresh_v(out); });
        }

        XStatus try_checkpoint_into(XUntypedBuffer& dst) const {
            return detail::try_v([&]() -> detail::vstatus { return dst.checkpoint_state_from_v(*this); });
        }

        /// Relayout of a sender that edits its content in place across ticks:
        /// the content is rewritten, in place and with the same values, as
        /// the image save_compact writes (preorder blocks, no holes, strings
        /// of at most 10 bytes inline, vectors with the slack of
        /// XCompactOptions{}). It sheds what the edits left behind (freed
        /// blocks, spare capacity), which every path that pays per used byte
        /// pays for: delta compares, key deltas, touches, clone, and the
        /// memory of the replicas, which hold the sender's layout. Call it
        /// between ticks, after the tick's sends; relayout_advised() says
        /// when. Only for content this process edits: never for a replica
        /// that applies deltas (its layout must stay its sender's).
        ///
        /// Afterwards used_end is the image's size and there is no free
        /// block. root() and proxies (XRef, nested ones too) stay
        /// valid and re-resolve; every plain reference, pointer, span or
        /// string_view into the payload is invalid (epoch() advances). Each
        /// delta stream from this buffer sends one larger delta next (a copy
        /// baseline compares everything, a touches baseline sends a key
        /// delta). The logical length and the committed pages stay (see
        /// reclaim_tail_pages()).
        ///
        /// ok also when the image would not be smaller: the content is then
        /// left as it is. Refused, with nothing changed and no failure
        /// recorded: inside a pin scope (borrowed), with a recorded failure
        /// (that error()), without a verified root of type T (no_root), on a
        /// storage failure (out_of_storage), when the scratch for the image
        /// cannot be allocated (host_allocation_failed; in no-exception builds
        /// a failing host allocation inside std::string terminates as the
        /// standard library does). The scratch is the thread's, kept up to
        /// 256 KiB.
        template <typename T>
        [[nodiscard]] XBUFFER_DETAIL_NOINLINE XStatus relayout() {
            using U = std::remove_cv_t<T>;
            if (!this->ok()) [[unlikely]]
                return XError{this->error(), "relayout<T>(): the buffer has a recorded failure (see clear_error())"};
            if (this->pinned())
                return XError{XErrc::borrowed, "relayout<T>(): a pin scope (edit, read, build) is open"};
            if (!this->template root_is<U>())
                return XError{XErrc::no_root, "relayout<T>(): no verified root object of type T"};
            std::string own;
            std::string* scratch = detail::relayout_thread_scratch();
            if (!scratch) scratch = &own;
            XStatus status = relayout_through<U>(*scratch);
            if (scratch->capacity() > detail::relayout_scratch_keep_max) std::string().swap(*scratch);
            return status;
        }

        /// True when relayout<T>() pays: used_end is at least twice the used
        /// size of the last relayout of this content, or of the image a
        /// relayout would write. That size is measured (one walk of the
        /// content) on the first call after the content changed hands: make,
        /// reset, a load, reload or clone_into, a move or swap, a move of the
        /// payload. Afterwards the call is a compare and a few loads. A
        /// relayout is advised again after the content doubles; after a
        /// known large shrink (a cleared inventory) call relayout() directly.
        /// False without a verified root of type T.
        template <typename T>
        XBUFFER_DETAIL_INLINE bool relayout_advised() noexcept {
            using U = std::remove_cv_t<T>;
            if (!this->template root_is<U>()) [[unlikely]] return false;
            if (this->relayout_mark_current()) [[likely]] return this->relayout_mark_reached();
            return relayout_advised_measure<U>();
        }

        MemoryStats stats() {
            return memory_stats(*this);
        }

    private:
        // relayout<T>() past its admission (a root of T, no pin scope, no
        // recorded failure): the image with slack into `scratch`, the plain
        // one when that is not smaller than used_end, nothing when neither
        // is; then the image replaces the content in place.
        template <typename T>
        XStatus relayout_through(std::string& scratch) {
            const std::uint32_t used = this->arena_unchecked()->used_end;
            XBUFFER_TRY {
                if (!write_relayout_image<T>(scratch, detail::relayout_slack_div) || scratch.size() >= used) {
                    if (!write_relayout_image<T>(scratch, 0))
                        return XError{XErrc::capacity_exceeded, "relayout<T>(): the content exceeds its payload"};
                    if (scratch.size() >= used) {
                        this->set_relayout_mark(used);
                        return {};
                    }
                }
            } XBUFFER_CATCH(...) {
#if !XBUFFER_NO_EXCEPTIONS
                return detail::current_exception_error();
#endif
            }
            if (!this->relayout_in_place(scratch.data(), scratch.size())) [[unlikely]]
                return XError{XErrc::out_of_storage, "relayout<T>(): the storage failed; the content is unchanged"};
            return {};
        }
        // save_compact's image of the content (slack_div as XCompactOptions)
        // into `out`, which keeps its storage for the next relayout. False:
        // the image exceeds the format's limit, or (when slack_div != 0) the
        // measured image with slack would not shrink used_end.
        template <typename T>
        bool write_relayout_image(std::string& out, std::uint32_t slack_div) {
            if (detail::VerifiedPathsAccess::try_save_compact_into<T>(*this, out, slack_div)) [[likely]] return true;
            // The writer wants room for used_end bytes without slack (the plain
            // image is never larger) and for the measured image with it.
            const std::size_t used = this->arena_unchecked()->used_end;
            std::size_t bound = used;
            if (slack_div != 0) {
                bound = detail::measure_compact(*detail::image_root<T>(*this),
                                                (std::numeric_limits<std::uint32_t>::max)(), slack_div);
                if (bound == 0 || bound >= used) return false;
            }
            out.reserve(bound + bound / 8);
            return detail::VerifiedPathsAccess::try_save_compact_into<T>(*this, out, slack_div);
        }
        // relayout_advised() on the first call for this content: the size of
        // the image a relayout would write becomes the mark.
        template <typename T>
        XBUFFER_DETAIL_NOINLINE bool relayout_advised_measure() noexcept {
            if (!this->template root_is<T>()) return false;
            const auto size = detail::measure_compact(*detail::image_root<T>(*this),
                                                      (std::numeric_limits<std::uint32_t>::max)(),
                                                      detail::relayout_slack_div);
            // Past the format's limit (0): never advised.
            this->set_relayout_mark(size != 0 ? size : (std::numeric_limits<std::uint32_t>::max)());
            return this->relayout_mark_reached();
        }

        // Small dense reload (reload_verified): an image of at most
        // small_reload_max bytes, which the inline bitmaps validate.
        static constexpr std::size_t small_reload_max = detail::WireGranuleIndex::inline_extent;

        // T's fixed header words: the magic and header size, then the
        // fingerprint.
        template <typename T>
        static constexpr std::array<std::uint64_t, 3> image_words() noexcept {
            return {XBufferCore::image_magic, detail::wire_schema_hash<T>(), detail::wire_root_type_id<T>()};
        }
        // The smallest image of T: the header and the root object.
        template <typename T>
        static constexpr std::size_t root_end = XWIRE_PAYLOAD_BEGIN + sizeof(detail::root_storage_t<T>);

        // A dense image of T: the wire is T's image with nothing else, so it
        // is copied as it is. The header's fixed words are T's, and its
        // used_bytes and extent count (one word: extent_count 0) are the
        // wire's size; the image holds the root and ends on a word. Any other
        // wire, valid or not, takes the general path (admit_wire_header),
        // which reports the first error.
        template <typename T>
        XBUFFER_DETAIL_INLINE static bool admit_image(std::span<const std::byte> data) noexcept {
            static_assert(offsetof(XWireHeader, used_bytes) == 24 && offsetof(XWireHeader, extent_count) == 28);
            static_assert(root_end<T> >= sizeof(XWireHeader));
            const std::uint64_t size = data.size_bytes();
            if (size < root_end<T> || (size & 7u) != 0) return false;
            const std::byte* at = data.data();
            XBUFFER_DETAIL_OPAQUE(at);
            std::uint64_t words[4];
            std::memcpy(words, at, sizeof(words));
            // Compared word by word with T's constants (immediates).
            constexpr auto image = image_words<T>();
            return words[0] == image[0] && words[1] == image[1] && words[2] == image[2] && words[3] == size;
        }

        // Wire admission shared by load_verified and reload_verified.
        template <typename T>
        static detail::vstatus admit_wire_header(std::span<const std::byte> data, XWireHeader& header,
                                                 const char* who, detail::WireLayout& layout) {
            static_assert(::xbuffer::detail::explain_wire_admission<std::remove_cvref_t<T>>(),
                "load_verified<T>() requires an admitted fixed-schema wire type.");
            XBUFFER_VTRY(detail::read_wire_header(data.data(), data.size_bytes(), who, header));
            if (header.root_type_id != detail::wire_root_type_id<T>()) {
                XBUFFER_VFAIL(XException, XErrc::root_type_mismatch, std::string(who) + ": root type id mismatch");
            }
            if (header.schema_hash != detail::wire_schema_hash<T>()) {
                XBUFFER_VFAIL(XException, XErrc::schema_mismatch, std::string(who) + ": schema hash mismatch");
            }
            return detail::parse_wire_layout(header, reinterpret_cast<const char*>(data.data()), data.size_bytes(),
                                             who, layout);
        }

        // The root of a loaded image of `used` bytes (T's, or its reflected
        // wrapper's, at offset 40), or null when the image cannot hold it.
        template <typename T>
        T* loaded_root(std::size_t used) noexcept {
            if (this->arena()->used_end != used || used < root_end<T>) return nullptr;
            return detail::find_root<T>(*this);
        }

        // Typed access to the root of T that a load admitted (at root_at).
        template <typename T>
        XBUFFER_DETAIL_INLINE void publish_loaded_root(T*) noexcept {
            typed_root_access_allowed_ = true;
            this->template bind_root<T>();
        }

        // Post-copy verification shared by load_verified and reload_verified:
        // the graph walk, with the image's free blocks (the directory and
        // its stacks, walked and checked as they are registered) tiling the
        // image with the live blocks.
        template <typename T>
        detail::vstatus finish_verified_load(std::size_t used, XMemoryResource* upstream, const char* who,
                                             detail::WireValidationScratch* retained = nullptr) {
            auto* root_ptr = loaded_root<T>(used);
            if (!root_ptr) {
                XBUFFER_VFAIL(XException, XErrc::root_mismatch, std::string(who) + ": root not found");
            }
            XBUFFER_VTRY(detail::verify_loaded_image(*root_ptr, *this, upstream, retained, who));
            publish_loaded_root<T>(root_ptr);
            return detail::vok();
        }

        // ---- Trust tier admit (xbuffer_receiver.hpp, XCheck::admit) ------
        // The wire parse and admission of reload_verified / load_verified
        // (header, fingerprint, extent table, capacity) and the same copy
        // into the arena, without the graph walk: only that the image holds
        // the root is checked. Everything else about the image, the free
        // blocks included, is the sender's promise: only for trusted links.
        template <typename T>
        XBUFFER_DETAIL_INLINE detail::vstatus finish_admitted_load(std::size_t used, const char* who) {
            auto* root_ptr = loaded_root<T>(used);
            if (!root_ptr) [[unlikely]] {
                XBUFFER_VFAIL(XException, XErrc::root_mismatch, std::string(who) + ": root not found");
            }
            publish_loaded_root<T>(root_ptr);
            return detail::vok();
        }

        // A dense image of T in place (each message of a stream): the header
        // compare, one copy and the stores that publish T's root at offset
        // 40, inline in the caller. Everything else takes the general path.
        template <typename T>
        XBUFFER_DETAIL_INLINE detail::vstatus reload_admit_v(std::span<const std::byte> data, const MaximumCapacity& fresh) {
            const std::size_t size = data.size_bytes();
            if (admit_image<T>(data) && this->can_reload_image_in_place(size)) [[likely]] {
                if (!this->reload_image_in_place(reinterpret_cast<const char*>(data.data()), size)) [[unlikely]]
                    return reload_storage_failed();
                publish_loaded_root<T>(detail::image_root<T>(*this));
                return detail::vok();
            }
            return reload_admit_general<T>(data, fresh);
        }

        // An injected storage failure of reload_image_in_place: the buffer
        // is left empty, as after any failed reload.
        XBUFFER_DETAIL_COLD detail::vstatus reload_storage_failed() {
            reset_arena(0);
            XBUFFER_VFAIL(XBadAlloc, XErrc::out_of_storage, detail::arena_failure_message);
        }

        // A buffer that has storage keeps its own limit; one without storage
        // (default constructed or moved from) takes the existing path with
        // the receiver's MaximumCapacity for its storage (see
        // reload_into_empty).
        template <typename T>
        XBUFFER_DETAIL_NOINLINE detail::vstatus reload_admit_general(std::span<const std::byte> data,
                                                                     const MaximumCapacity& fresh) {
            if (this->data() == nullptr) [[unlikely]] return reload_admit_into_empty<T>(data, fresh);
            return reload_admit_general<T>(data);
        }
        template <typename T>
        XBUFFER_DETAIL_COLD detail::vstatus reload_admit_into_empty(std::span<const std::byte> data,
                                                                    const MaximumCapacity& fresh) {
            const XGrowPolicy own = this->growth_policy();
            XBUFFER_ROLLBACK_BEGIN
                XBUFFER_VTRY(this->create_receiver_storage(std::min<size_type>(data.size_bytes(), fresh.value),
                                                           fresh));
                XBUFFER_VTRY(reload_admit_general<T>(data));
            XBUFFER_ROLLBACK_END(this->drop_receiver_storage(own))
            return detail::vok();
        }

        template <typename T>
        XBUFFER_DETAIL_NOINLINE detail::vstatus reload_admit_general(std::span<const std::byte> data) {
            constexpr const char* who = "XReceiver::reload<T, admit>()";
            XBUFFER_ROLLBACK_BEGIN
                XWireHeader header{};
                detail::WireLayout layout;
                XBUFFER_VTRY(admit_wire_header<T>(data, header, who, layout));
                XBUFFER_VTRY(reinit_from_wire({layout.stored, layout.extents, layout.extent_count}, header.used_bytes));
                XBUFFER_VTRY(finish_admitted_load<T>(header.used_bytes, who));
            XBUFFER_ROLLBACK_END(reset_arena(0))
            return detail::vok();
        }

        // load_verified_v with the admit check: into this default-constructed buffer.
        // Dense slot-sized images take the direct slot fast path (matching
        // plan_storage + init_from_wire + finish_admitted_load); everything else
        // falls through to load_admit_general.
        template <typename T>
        XBUFFER_DETAIL_INLINE detail::vstatus load_admit_v(std::span<const std::byte> data, MaximumCapacity cap) {
            const std::size_t size = data.size_bytes();
            if (admit_image<T>(data) && size <= cap.value && cap.value <= MAX_PAYLOAD &&
                cap.growth == XGrowPolicy::Explicit && !cap.pool.enabled() &&
                cap.storage != XStorage::Pinned && detail::SlotGeometry::enabled &&
                size <= SLOT_MAX) [[likely]] {
                const bool movable = cap.value > detail::SlotGeometry::max_payload;
                const std::size_t cls = detail::SlotGeometry::class_for(movable ? size : cap.value);
                if (!this->init_slot_image_direct(cls, cap.value, movable,
                                                  reinterpret_cast<const char*>(data.data()), size)) [[unlikely]] {
                    XBUFFER_VFAIL(XBadAlloc, XErrc::out_of_storage, detail::arena_failure_message);
                }
                publish_loaded_root<T>(detail::image_root<T>(*this));
                return detail::vok();
            }
            return load_admit_general<T>(data, cap);
        }

        template <typename T>
        XBUFFER_DETAIL_NOINLINE detail::vstatus load_admit_general(std::span<const std::byte> data, MaximumCapacity cap) {
            constexpr const char* who = "XReceiver::load<T, admit>()";
            XWireHeader header{};
            detail::WireLayout layout;
            XBUFFER_VTRY(admit_wire_header<T>(data, header, who, layout));
            const auto used = static_cast<std::size_t>(header.used_bytes);
            XBUFFER_VTRY(detail::require_wire_within_capacity(used, cap.value, true, who));
            XBUFFER_VTRY(init_wire_v(WirePayload{layout.stored, layout.extents, layout.extent_count}, used, cap));
            return finish_admitted_load<T>(used, who);
        }

        void require_typed_root_access(const char* message) const {
            if (!typed_root_access_allowed_) {
                XBUFFER_THROW(XException(XErrc::no_root, message));
            }
        }

        detail::vstatus require_typed_root_access_v(const char* message) const {
            if (!typed_root_access_allowed_) {
                XBUFFER_VFAIL(XException, XErrc::no_root, message);
            }
            return detail::vok();
        }

        // T's fingerprint in the image header (only a type with a schema name
        // has one, and only such a type is sent). make<T>() writes it; a
        // buffer whose root key is such a T holds it (make<T>(), a load or
        // delta of T, a clone), so a save copies the image as it is.
        template <typename T>
        void write_fingerprint() noexcept {
            auto* sm = this->arena();
            sm->schema_hash = detail::wire_schema_hash<T>();
            sm->root_type_id = detail::wire_root_type_id<T>();
        }
        template <typename T>
        bool holds_fingerprint() const noexcept {
            using U = std::remove_cv_t<T>;
            if constexpr (has_schema_name_v<U>) {
                const auto* sm = this->arena();
                return sm && sm->schema_hash == detail::wire_schema_hash<U>() &&
                       sm->root_type_id == detail::wire_root_type_id<U>();
            } else {
                return true;
            }
        }

        template <typename T>
        void require_schema_match(const char* message) const {
            if (this->root_named() && !matches_schema<T>()) {
                XBUFFER_THROW(XException(XErrc::schema_mismatch, message));
            }
        }

        template <typename T>
        detail::vstatus require_schema_match_v(const char* message) const {
            if (this->root_named() && !matches_schema<T>()) {
                XBUFFER_VFAIL(XException, XErrc::schema_mismatch, message);
            }
            return detail::vok();
        }

    };

    // XUntypedBuffer adds its two pointers to XBufferCore and nothing else: a new
    // flag goes into XBufferCore's padding, so that vectors of XUntypedBuffer and
    // std::optional<XUntypedBuffer> members keep their size. The pointers fit in the
    // tail padding of the 64-byte aligned XBufferCore where an ABI reuses it
    // (Itanium); elsewhere (MSVC) they take one more 64-byte unit.
    static_assert(alignof(XBufferCore) == 64 && sizeof(XBufferCore) == 256, "XBufferCore: four 64-byte lines");
    static_assert(sizeof(XUntypedBuffer) == sizeof(XBufferCore) || sizeof(XUntypedBuffer) == sizeof(XBufferCore) + 64,
                  "XUntypedBuffer grew: put the new field into XBufferCore's padding");

    // Open direct reload of one XUntypedBuffer (XUntypedBuffer::begin_verified_reload).
    template <typename T>
    class VerifiedReloadToken {
    public:
        VerifiedReloadToken(VerifiedReloadToken&& other) noexcept
            : buffer_(std::exchange(other.buffer_, nullptr)), table_(other.table_), used_(other.used_),
              extents_(other.extents_), clean_from_(other.clean_from_), received_(other.received_),
              complete_(other.complete_) {}
        VerifiedReloadToken& operator=(VerifiedReloadToken&&) = delete;
        VerifiedReloadToken(const VerifiedReloadToken&) = delete;
        VerifiedReloadToken& operator=(const VerifiedReloadToken&) = delete;
        ~VerifiedReloadToken() { if (buffer_) abort(); }

        explicit operator bool() const noexcept { return buffer_ != nullptr; }
        // The image: [0, used_bytes) of the buffer, its header first.
        std::span<std::byte> image_bytes() const noexcept {
            return buffer_ ? std::span<std::byte>(reinterpret_cast<std::byte*>(buffer_->data()), used_)
                           : std::span<std::byte>{};
        }
        std::span<std::byte> extent_bytes() const noexcept {
            return buffer_ ? std::span<std::byte>(table_, extents_ * 8u) : std::span<std::byte>{};
        }
        // image_bytes counts the image's bytes including sparse gaps
        // (used_bytes).
        void complete(std::size_t image_bytes, std::size_t extent_bytes = 0) noexcept {
            received_ = {image_bytes, extent_bytes};
            complete_ = true;
        }

        /// Verifies and publishes the received wire; consumes the token.
        void finish() {
            XBUFFER_VREQUIRE(finish_v());
        }

        /// finish() without exceptions: ok, or the code and message finish()
        /// would have thrown. Consumes the token either way.
        XStatus try_finish() {
            return detail::try_v([&] { return finish_v(); });
        }

    private:
        detail::vstatus finish_v() {
            constexpr const char* who = "reload_verified<T>()";
            auto* buffer = std::exchange(buffer_, nullptr);
            if (!buffer) XBUFFER_VFAIL(XException, XErrc::invalid_state, "verified reload: token consumed");
            struct Close { XUntypedBuffer& b; ~Close() { b.direct_reload_open_ = false; } } close{*buffer};
            XBUFFER_ROLLBACK_BEGIN
                if (!complete_ || received_[0] != used_ || received_[1] != extents_ * 8u)
                    XBUFFER_VFAIL(XException, XErrc::incomplete_input, "verified reload: incomplete input");
                // admit_wire_header and parse_wire_layout, with the lengths
                // fixed by begin instead of read from one wire.
                auto* base = buffer->data();
                XWireHeader header;
                XBUFFER_VTRY(detail::read_wire_header(base, used_, who, header));
                if (header.root_type_id != detail::wire_root_type_id<T>())
                    XBUFFER_VFAIL(XException, XErrc::root_type_mismatch, std::string(who) + ": root type id mismatch");
                if (header.schema_hash != detail::wire_schema_hash<T>())
                    XBUFFER_VFAIL(XException, XErrc::schema_mismatch, std::string(who) + ": schema hash mismatch");
                XBUFFER_VTRY(detail::check_wire_extent(header, who));
                if (header.used_bytes != used_ || header.extent_count != extents_)
                    XBUFFER_VFAIL(XException, XErrc::size_mismatch, std::string(who) + ": used size mismatch");
                std::vector<XBufferCore::WireHole> gaps;
                std::uint64_t stored;
                XBUFFER_VTRY(detail::parse_extent_table(reinterpret_cast<const char*>(table_), extents_,
                                                        header.used_bytes, who, gaps, stored));
                // Gaps read as zero, as in assign_extents: clear what an
                // earlier content may have left below clean_from_.
                for (const auto& gap : gaps) {
                    const auto end = std::min<std::size_t>(std::size_t(gap.offset) + gap.bytes, clean_from_);
                    if (gap.offset < end) std::memset(base + gap.offset, 0, end - gap.offset);
                }
                buffer->arena()->extent_count = 0;
                buffer->take_loaded_free_state();
                XBUFFER_VTRY(buffer->check_reinit_payload());
                XBUFFER_VTRY(buffer->template finish_verified_load<T>(used_, default_memory_resource(),
                                                                      who, &buffer->retained_reload_scratch()));
            XBUFFER_ROLLBACK_END(buffer->reset_arena(0))
            return detail::vok();
        }

        friend class XUntypedBuffer;
        VerifiedReloadToken(XUntypedBuffer& buffer, std::byte* table, std::size_t used, std::size_t extents,
                            std::size_t clean_from) noexcept
            : buffer_(&buffer), table_(table), used_(used), extents_(extents), clean_from_(clean_from) {}
        void abort() noexcept {
            auto* buffer = std::exchange(buffer_, nullptr);
            buffer->reset_arena(0);
            buffer->direct_reload_open_ = false;
        }

        XUntypedBuffer* buffer_;
        std::byte* table_;
        std::size_t used_, extents_, clean_from_;
        std::array<std::size_t, 2> received_{};
        bool complete_ = false;
    };

    // The capacity of a buffer (tier 1 code never names the low-level classes):
    // xbuffer::maximum_capacity(bytes) and xbuffer::relocating(maximum), each with
    // .with_growth / .with_pool / .with_storage / .with_reserve.
    using MaximumCapacity = XBufferCore::MaximumCapacity;
    inline MaximumCapacity maximum_capacity(std::size_t bytes) noexcept { return XBufferCore::maximum_capacity(bytes); }
    inline MaximumCapacity relocating(std::size_t maximum = XBufferCore::MAX_PAYLOAD) noexcept {
        return XBufferCore::relocating(maximum);
    }
    // Storage tuning (experimental): the process-wide slot storage
    // (xbuffer_slot_storage.hpp).
    inline void trim_slot_storage() noexcept { XBufferCore::trim_slot_storage(); }
    inline XSlotStorageStats slot_storage_stats() noexcept { return XBufferCore::slot_storage_stats(); }

    // XBuffer<T>: the buffer of one root type T, the library's one public
    // buffer class (docs/USER_GUIDE.md). Every member is a thin forward to the
    // low-level untyped class XUntypedBuffer, which raw() returns; that class
    // and everything reached through it carry no compatibility promise (the
    // library's own tests, benchmarks and tools use them).
    template<typename T>
    class XBuffer : private XUntypedBuffer {
        // The constructors of XUntypedBuffer, for create() only. Forced inline,
        // and the capacity copied once, straight into the base's parameter, as
        // the inherited constructors they replace did: the machine code of
        // create() stays what it was.
        struct construct_tag {};
        XBUFFER_DETAIL_INLINE XBuffer(construct_tag, std::size_t size) : XUntypedBuffer(size) {}
        XBUFFER_DETAIL_INLINE XBuffer(construct_tag, std::size_t size, const MaximumCapacity& cap)
            : XUntypedBuffer(size, cap) {}

    public:
        using MaximumCapacity = xbuffer::MaximumCapacity;

        /// An empty buffer (no root): the destination of XReceiver::reload.
        XBuffer() = default;
        XBuffer(XBuffer&&) noexcept = default;
        XBuffer& operator=(XBuffer&&) noexcept = default;
        /// A typed buffer over a low-level one (tests, benchmarks, tools).
        explicit XBuffer(XUntypedBuffer&& other) noexcept
            : XUntypedBuffer(std::move(other)) {}

        void swap(XBuffer& other) noexcept { XUntypedBuffer::swap(other); }
        friend void swap(XBuffer& a, XBuffer& b) noexcept { a.swap(b); }

        // ---- Create -------------------------------------------------------
        static XBuffer create(std::size_t reserve_bytes = 4096) {
            XBuffer xbuf(construct_tag{}, reserve_bytes);
            (void)xbuf.XUntypedBuffer::template make<T>();
            return xbuf;
        }

        static XBuffer create(std::size_t initial_bytes, MaximumCapacity cap) {
            XBuffer xbuf(construct_tag{}, initial_bytes, cap);
            (void)xbuf.XUntypedBuffer::template make<T>();
            return xbuf;
        }

        /// Non-throwing buffer creation (safe in -fno-exceptions builds).
        static XResult<XBuffer> try_create(std::size_t reserve_bytes = 4096) {
            auto created = XUntypedBuffer::try_create<T>(reserve_bytes);
            if (!created) return created.error();
            return XResult<XBuffer>(XBuffer(std::move(*created)));
        }

        static XResult<XBuffer> try_create(std::size_t initial_bytes, MaximumCapacity cap) {
            auto created = XUntypedBuffer::try_create<T>(initial_bytes, cap);
            if (!created) return created.error();
            return XResult<XBuffer>(XBuffer(std::move(*created)));
        }

        // ---- Limits -------------------------------------------------------
        /// This buffer's limit (the payload never grows past it).
        size_type maximum_capacity() const noexcept { return XUntypedBuffer::maximum_capacity(); }
        using XUntypedBuffer::growth_policy;
        using XUntypedBuffer::set_growth_policy;
        using XUntypedBuffer::grow;
        using XUntypedBuffer::shrink_to_fit;
        using XUntypedBuffer::get_size;
        using XUntypedBuffer::address_stable;
        using XUntypedBuffer::prefetch_for_update;
        /// Storage tuning (experimental): the reservation, its enabled part,
        /// returning the tail pages of a VM reservation, and prefault(): every
        /// page of the current storage made resident and writable before a
        /// latency-critical period, no byte changed (USER_GUIDE section 9).
        using XUntypedBuffer::reserved_bytes;
        using XUntypedBuffer::accessible_bytes;
        using XUntypedBuffer::reclaim_tail_pages;
        using XUntypedBuffer::prefault;

        // ---- Access -------------------------------------------------------
        /// A proxy of the root: valid across moves of the payload and of this
        /// buffer, fail-soft (xbuffer_proxy.hpp). With a field list
        /// (XBUFFER_RECORD) its fields have named accessors:
        /// buf.root().units().emplace_back().hp() = 5.
        XRef<T> root() noexcept { return XUntypedBuffer::ref<T>(); }
        /// A plain reference to the root, with no protection: it dangles when
        /// the payload moves (a Relocating buffer growing past its reservation,
        /// grow() of a movable buffer). Prefer root(), or a pin scope (edit /
        /// read), whose plain references cannot dangle.
        T& plain_root() { return XUntypedBuffer::root<T>(); }
        /// Pin scopes: f gets a plain reference to the root that cannot dangle.
        template <typename F>
        bool edit(F&& f, size_type expected_growth = 0) { return XUntypedBuffer::edit<T>(std::forward<F>(f), expected_growth); }
        template <typename F>
        decltype(auto) read(F&& f) { return XUntypedBuffer::read<T>(std::forward<F>(f)); }
        /// Empties the buffer and makes a new root; a proxy of it (proxies
        /// of the old content become stale).
        XRef<T> reset() {
            (void)XUntypedBuffer::reset<T>();
            return XUntypedBuffer::ref<T>();
        }
        /// Returns true if a root object exists.
        bool has_root() { return XUntypedBuffer::has_root<T>(); }

        // ---- Errors -------------------------------------------------------
        using XUntypedBuffer::ok;
        using XUntypedBuffer::error;
        using XUntypedBuffer::clear_error;

        // ---- Send ---------------------------------------------------------
        XBUFFER_DETAIL_INLINE std::string save_verified(XSaveOptions options = {}) { return XUntypedBuffer::save_verified<T>(options); }
        void save_verified_into(std::string& out, XSaveOptions options = {}) {
            XUntypedBuffer::save_verified_into<T>(out, options);
        }
        XResult<std::string> try_save_verified(XSaveOptions options = {}) {
            return XUntypedBuffer::try_save_verified<T>(options);
        }
        XStatus try_save_verified_into(std::string& out, XSaveOptions options = {}) {
            return XUntypedBuffer::try_save_verified_into<T>(out, options);
        }
        std::string save_compact(XCompactOptions options = {}) { return XUntypedBuffer::save_compact<T>(options); }
        void save_compact_into(std::string& out, XCompactOptions options = {}) { XUntypedBuffer::save_compact_into<T>(out, options); }
        /// Composed save (experimental): the compact wire with fields assigned on the way (xassign).
        template <typename A0, typename... A>
        void save_compact_into(std::string& out, XCompactOptions options, const XAssign<A0>& first,
                               const XAssign<A>&... rest) {
            XUntypedBuffer::save_compact_into<T>(out, options, first, rest...);
        }
        XResult<std::string> try_save_compact(XCompactOptions options = {}) {
            return XUntypedBuffer::try_save_compact<T>(options);
        }
        XStatus try_save_compact_into(std::string& out, XCompactOptions options = {}) {
            return XUntypedBuffer::try_save_compact_into<T>(out, options);
        }
        template <typename... M>
        [[nodiscard]] std::size_t save_compact_into(std::span<char> out, XCompactOptions options = {},
                                                    const XAssign<M>&... assigns) {
            return XUntypedBuffer::save_compact_into<T>(out, options, assigns...);
        }
        template <typename... M>
        [[nodiscard]] XResult<std::size_t> try_save_compact_into(std::span<char> out, XCompactOptions options = {},
                                                                 const XAssign<M>&... assigns) {
            return XUntypedBuffer::try_save_compact_into<T>(out, options, assigns...);
        }
        template <typename... M>
        [[nodiscard]] std::size_t save_compact_at(std::string& out, std::size_t offset, XCompactOptions options = {},
                                                  const XAssign<M>&... assigns) {
            return XUntypedBuffer::save_compact_at<T>(out, offset, options, assigns...);
        }
        template <typename... M>
        [[nodiscard]] XResult<std::size_t> try_save_compact_at(std::string& out, std::size_t offset,
                                                               XCompactOptions options = {},
                                                               const XAssign<M>&... assigns) {
            return XUntypedBuffer::try_save_compact_at<T>(out, offset, options, assigns...);
        }
        template <typename A0, typename... A>
        XStatus try_save_compact_into(std::string& out, XCompactOptions options, const XAssign<A0>& first,
                                      const XAssign<A>&... rest) {
            return XUntypedBuffer::try_save_compact_into<T>(out, options, first, rest...);
        }

        // ---- Receive into a new buffer (full validation) ------------------
        /// A new buffer holding `data` (at most `cap`, default the default
        /// maximum capacity), with the full check; throws XException on a
        /// rejected wire. Receivers that reuse one buffer use XReceiver.
        static XBuffer load(XByteView data, std::optional<MaximumCapacity> cap = std::nullopt) {
            XBuffer xbuf;
            XBUFFER_VREQUIRE(xbuf.load_verified_v<T>(data, cap, default_memory_resource()));
            return xbuf;
        }
        /// load without exceptions: the buffer, or the code and message load would have thrown.
        static XResult<XBuffer> try_load(XByteView data, std::optional<MaximumCapacity> cap = std::nullopt) {
            return detail::try_v_emplace<XBuffer>([&](XBuffer& xbuf) {
                return xbuf.load_verified_v<T>(data, cap, default_memory_resource());
            });
        }

        // ---- Deltas (docs/DELTA_SYNC.md) ----------------------------------
        XBUFFER_DETAIL_INLINE XDeltaStats save_delta_into(std::string& out, XDeltaBaseline& baseline,
                                                          XDeltaOptions options = {}) {
            return XUntypedBuffer::save_delta_into<T>(out, baseline, options);
        }
        XBUFFER_DETAIL_INLINE std::size_t save_delta_into(std::span<char> out, XDeltaBaseline& baseline,
                                                          XDeltaOptions options = {}) {
            return XUntypedBuffer::save_delta_into<T>(out, baseline, options);
        }
        std::string save_delta(XDeltaBaseline& baseline, XDeltaOptions options = {}) {
            return XUntypedBuffer::save_delta<T>(baseline, options);
        }
        XResult<XDeltaStats> try_save_delta_into(std::string& out, XDeltaBaseline& baseline,
                                                 XDeltaOptions options = {}) {
            return XUntypedBuffer::try_save_delta_into<T>(out, baseline, options);
        }
        XResult<std::size_t> try_save_delta_into(std::span<char> out, XDeltaBaseline& baseline,
                                                 XDeltaOptions options = {}) {
            return XUntypedBuffer::try_save_delta_into<T>(out, baseline, options);
        }
        XResult<std::string> try_save_delta(XDeltaBaseline& baseline, XDeltaOptions options = {}) {
            return XUntypedBuffer::try_save_delta<T>(baseline, options);
        }
        using XUntypedBuffer::touch;
        using XUntypedBuffer::touch_set;
        using XUntypedBuffer::stop_delta_tracking;

        // ---- Copies and layout --------------------------------------------
        XBuffer clone() const { return XBuffer(XUntypedBuffer::clone()); }
        void clone_into(XBuffer& dst) const { XUntypedBuffer::clone_into(dst); }
        XResult<XBuffer> try_clone() const {
            auto cloned = XUntypedBuffer::try_clone();
            if (!cloned) return cloned.error();
            return XResult<XBuffer>(XBuffer(std::move(*cloned)));
        }
        XStatus try_clone_into(XBuffer& dst) const { return XUntypedBuffer::try_clone_into(dst); }
        /// Experimental: see XUntypedBuffer::try_checkpoint.
        XResult<XBuffer> try_checkpoint() const {
            auto copy = XUntypedBuffer::try_checkpoint();
            if (!copy) return copy.error();
            return XResult<XBuffer>(XBuffer(std::move(*copy)));
        }
        XStatus try_checkpoint_into(XBuffer& dst) const { return XUntypedBuffer::try_checkpoint_into(dst); }
        /// Relayout of a sender's content in place (see XUntypedBuffer::relayout).
        [[nodiscard]] XStatus relayout() { return XUntypedBuffer::relayout<T>(); }
        bool relayout_advised() noexcept { return XUntypedBuffer::relayout_advised<T>(); }

        // ---- Low level (USER_GUIDE "Low-level interface": no promise) -----
        XUntypedBuffer& raw() noexcept { return *this; }
        const XUntypedBuffer& raw() const noexcept { return *this; }
    };
} // namespace xbuffer

#endif // XBUFFER_BUFFER_HPP
