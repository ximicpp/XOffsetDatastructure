#pragma once

// Included after the main definitions. Standalone inclusion is also supported.
#include "xoffsetdatastructure.hpp"
#include <array>
#include <tuple>


namespace XOffsetDatastructure {
namespace detail {
    inline bool verified_paths_intersect(const void* a, std::size_t an,
                                         const void* b, std::size_t bn) noexcept {
        if (!an || !bn) return false;
        const auto x = reinterpret_cast<std::uintptr_t>(a);
        const auto y = reinterpret_cast<std::uintptr_t>(b);
        // x <= y ? y - x < an : x - y < bn, as one unsigned comparison: the
        // ranges meet iff x - y lies in (-an, bn), i.e. x - y + an - 1 < an + bn - 1
        // (modulo 2^64), while an + bn - 1 does not wrap.
        const std::size_t span = an + (bn - 1);
        if (span < an) [[unlikely]] return x <= y ? y - x < an : x - y < bn;
        return x - y + (an - 1) < span;
    }

    // save_compact's admission (below): every stored type at most 8-aligned.
    template <class U> consteval bool compact_direct_supported();
    // The automatic emission reads T's own container heads (below).
    template <class T> consteval bool root_spare_scanned();
    template <class T>
    XOFFSET_DETAIL_INLINE bool root_spare_compact(XBufferCore& source, std::uint64_t used,
                                                  std::uint64_t free_bytes) noexcept;

    // Out of line: its hole vector and graph walk stay out of header's frame.
    template<class T>
    XOFFSET_DETAIL_NOINLINE vstatus VerifiedPathsAccess::rebuild_free_table_v(T& root, XBufferCore& source) {
        std::vector<XBufferCore::WireHole> holes;
        XOFFSET_VTRY(verify_structural_wire_graph(root, source, default_memory_resource(),
                                                  nullptr, 0, false, &holes));
        return source.replace_free_blocks_v(holes);
    }

    template<class T>
    XOFFSET_DETAIL_NOINLINE void VerifiedPathsAccess::rebuild_free_table(T& root, XBufferCore& source) {
        XOFFSET_VREQUIRE(rebuild_free_table_v<T>(root, source));
    }

    template<class T, bool ImageDirectory>
    vstatus VerifiedPathsAccess::header_v(XBufferCore& source, XWireHeader& out_header) {
        static_assert(member_types_explained_v<T> && is_wire_admitted_v<T>,
            "XOffset: T cannot be sent or received: it is not an admitted wire type. The other errors "
            "of this build say why (a member type, a base class, the layout, or a missing field list).");
#ifdef XOFFSET_REJECT_IMPLICIT_PADDING
        static_assert(!has_implicit_padding_v<T>,
            "XOFFSET_REJECT_IMPLICIT_PADDING: the wire type has implicit padding (threat model T5/P3)");
#endif
        // A root key of T is what root<T>() reads: make<T>() or a verified
        // load of T admitted it, so typed access and the schema binding are
        // as the checks below find them and the root is at root_at. Any
        // other key runs those checks and the lookup.
        T* root = source.template root_is<T>() ? image_root<T>(source) : nullptr;
        if (!root) {
            if (!source.typed_root_access_allowed_)
                XOFFSET_VFAIL(XException, XErrc::no_root, "verified paths: typed source required");
            const auto* image = source.arena();
            if (source.root_named() && image &&
                (image->root_type_id != wire_root_type_id<T>() || image->schema_hash != wire_schema_hash<T>()))
                XOFFSET_VFAIL(XException, XErrc::schema_mismatch, "verified paths: schema mismatch");
        }
        const auto* arena = source.arena();
        if (!arena || arena->magic != XBufferCore::image_magic)
            XOFFSET_VFAIL(XException, XErrc::invalid_payload_header, "verified paths: payload header mismatch");
        if (arena->used_end < XBufferCore::min_payload_size() ||
            arena->used_end > source.get_size() || arena->used_end > XBufferCore::MAX_PAYLOAD)
            XOFFSET_VFAIL(XException, XErrc::invalid_payload_header, "verified paths: payload used_end out of range");
        if (!root) {
            root = find_root<T>(source);
            if (!root) XOFFSET_VFAIL(XException, XErrc::root_mismatch, "verified paths: root not found");
        }
        // The free state travels in the image: recompute it exactly if a
        // host allocation failure (or an unverified load) left it incomplete.
        if constexpr (ImageDirectory) {
            if (!source.free_table_complete()) [[unlikely]] XOFFSET_VTRY(rebuild_free_table_v<T>(*root, source));
        }
        const auto* sm = source.arena();
        out_header = make_wire_header<T>(sm->used_end, sm->free_dir, sm->free_bytes);
        return vok();
    }

    template<class T>
    XWireHeader VerifiedPathsAccess::header(XBufferCore& source) {
        XWireHeader h{};
        XOFFSET_VREQUIRE(header_v<T>(source, h));
        return h;
    }

    // The output must not alias the source's storage (or hold it).
    XOFFSET_DETAIL_INLINE vstatus save_check_alias_v(const std::string& out, const XBufferCore& candidate) {
        if (out.capacity() == (std::numeric_limits<std::size_t>::max)())
            XOFFSET_VFAIL_STD(std::length_error, XErrc::length_error,
                              "save_verified_into: output capacity overflows alias range");
        if (verified_paths_intersect(&out, sizeof(out), candidate.get_address(), candidate.get_size()) ||
            verified_paths_intersect(out.data(), out.capacity() + 1, candidate.get_address(), candidate.get_size()))
            XOFFSET_VFAIL(XException, XErrc::invalid_state, "save_verified_into: output aliases source storage");
        return vok();
    }

    XOFFSET_DETAIL_INLINE void save_check_alias(const std::string& out, const XBufferCore& candidate) {
        XOFFSET_VREQUIRE(save_check_alias_v(out, candidate));
    }

    // Reuse the output when the held blocks can be described directly. For
    // other formats or a growing output, settle them in an independent owner.
    template<class T>
    XOFFSET_DETAIL_NOINLINE vstatus VerifiedPathsAccess::save_quarantined_into_v(
            XBufferCore& source, std::string& out, XSaveOptions options) {
        XOFFSET_VTRY(save_check_alias_v(out, source));
        if (write_reserved_checkpoint<T>(source, out, options.emission)) return vok();
        const auto id = identity(source);
        const auto used = source.arena()->used_end;
        const auto dir = source.arena()->free_dir;
        const auto free_bytes = source.arena()->free_bytes;
        const auto held = source.quarantine_.size();
        XBuffer image;
        XOFFSET_VTRY(source.clone_deferred_into_v(image, id));
        auto check_source = [&]() -> vstatus {
            XBufferCore* current = nullptr;
            XOFFSET_VTRY(owner_v(id, current));
            XOFFSET_VTRY(save_check_alias_v(out, *current));
            const auto* h = current->arena();
            if (!h || !current->has_deferred_frees() || h->used_end != used ||
                h->free_dir != dir || h->free_bytes != free_bytes || current->quarantine_.size() != held)
                XOFFSET_VFAIL(XException, XErrc::invalid_state, "save_verified_into: source changed during checkpoint");
            return vok();
        };
        if (options.emission == XWireEmission::dense) {
            XWireHeader h{};
            XOFFSET_VTRY(header_v<T>(image, h));
            if (h.used_bytes > out.capacity()) out.reserve(h.used_bytes);
            XOFFSET_VTRY(check_source());
            return save_into_v<T>(image, out, options);
        }
        // Gap lists and compact sizing may allocate. Publish only after the
        // original source and the destination still pass their checks.
        std::string staged;
        XOFFSET_VTRY(save_into_v<T>(image, staged, options));
        XOFFSET_VTRY(check_source());
        if (staged.size() > out.capacity()) out.swap(staged);
        else out.assign(staged);
        return vok();
    }

    // A dense wire into a reused output (each message of a stream) is
    // written by save_small_into, inline in this function's small frame;
    // every other save takes save_into_general, whose locals (gap list,
    // reserve path) a message written here does not touch.
    template<class T>
    void VerifiedPathsAccess::save_into(XBufferCore& source, std::string& out, XSaveOptions options) {
        if (source.has_deferred_frees()) [[unlikely]] {
            XOFFSET_VREQUIRE(save_quarantined_into_v<T>(source, out, options));
            return;
        }
        if (save_small_into<T, false>(source, out, options.emission)) [[likely]] return;
        save_into_general<T>(source, out, options);
    }

    template<class T>
    vstatus VerifiedPathsAccess::save_into_v(XBufferCore& source, std::string& out, XSaveOptions options) {
        if (source.has_deferred_frees()) [[unlikely]] return save_quarantined_into_v<T>(source, out, options);
        if (!source.send_flags_clear()) [[unlikely]] {
            if (source.spare_watched() && options.emission == XWireEmission::automatic) {
                bool handled = false;
                XOFFSET_VTRY(save_watched_into_v<T>(source, out, handled));
                if (handled) return vok();
                return save_into_general_v<T>(source, out, options);
            }
            if (!source.free_table_complete())
                return save_into_general_v<T>(source, out, options);
        }
        if (source.template root_is<T>()) {
            const auto* arena = source.arena();
            if constexpr (root_spare_scanned<T>()) {
                if (options.emission == XWireEmission::automatic && arena && arena->used_end >= wire_spare_scan_min) {
                    bool handled = false;
                    XOFFSET_VTRY(save_root_spare_into_v<T>(source, out, handled));
                    if (handled) return vok();
                }
            }
        }
        if (save_small_into<T, false>(source, out, options.emission)) [[likely]] return vok();
        return save_into_general_v<T>(source, out, options);
    }

    // Images below this size are copied by save_small_into (the copier
    // prefaults larger outputs).
    inline constexpr std::size_t save_small_max = std::size_t(1) << 20;

    // save_into_general's fast path for an image that goes as it is: no
    // emission skips a byte of it or sends it compact, it is below
    // save_small_max (automatic, for a root whose own spare counts:
    // wire_spare_scan_min) and the reused output holds it. The wire is the image,
    // fingerprint included: one copy, written inline. False (nothing done)
    // for anything else. From the header: zero_runs below
    // wire_zero_scan_min_payload; automatic and free_runs below 512 free
    // bytes (one compare), and with `Band` (save_into_general's first step)
    // also with more, as long as automatic is below the compact share and
    // free_runs below one run.
    template<class T, bool Band>
    XOFFSET_DETAIL_INLINE bool VerifiedPathsAccess::save_small_into(XBufferCore& source, std::string& out,
                                                                        XWireEmission emission) {
        static_assert(member_types_explained_v<T> && is_wire_admitted_v<T>,
            "XOffset: T cannot be sent or received: it is not an admitted wire type. The other errors "
            "of this build say why (a member type, a base class, the layout, or a missing field list).");
#ifdef XOFFSET_REJECT_IMPLICIT_PADDING
        static_assert(!has_implicit_padding_v<T>,
            "XOFFSET_REJECT_IMPLICIT_PADDING: the wire type has implicit padding (threat model T5/P3)");
#endif
        // header's checks for the state this path admits: a root key of T
        // (typed access and schema binding as make<T>() or a verified load
        // of T left them, and T's fingerprint in the image header), a
        // complete free state, and a used end below save_small_max. Anything
        // else takes save_into_general, which runs them all.
        // Without Band (each message's first test) one load tests the free
        // state and the spare watch together; a buffer whose watch holds
        // heads sends with automatic emission through save_watched_into.
        if (!source.template root_is<T>()) return false;
        if constexpr (Band) {
            if (!source.free_table_complete()) return false;
        } else if (!source.send_flags_clear()) [[unlikely]] {
            if (source.spare_watched() && emission == XWireEmission::automatic)
                return save_watched_into<T>(source, out);
            if (!source.free_table_complete()) return false;
        }
        const auto* image = static_cast<const char*>(source.get_address());
        const auto* arena = std::launder(reinterpret_cast<const XBufferCore::arena_header*>(image));
        const std::size_t used = arena->used_end;
        // From wire_spare_scan_min used bytes the automatic emission also
        // counts the spare capacity of the root's own containers: such a
        // message is sent out of line (save_root_spare_into) from the
        // compare below.
        std::size_t small_max = save_small_max;
        if constexpr (!Band && root_spare_scanned<T>())
            if (emission == XWireEmission::automatic) small_max = wire_spare_scan_min;
        if (used >= small_max) {
            if constexpr (!Band && root_spare_scanned<T>())
                if (emission == XWireEmission::automatic) return save_root_spare_into<T>(source, out);
            return false;
        }
        static_assert(wire_auto_compact_min_free <= wire_free_run_min_gap);
        if (emission == XWireEmission::automatic || emission == XWireEmission::free_runs) {
            if constexpr (Band) {
                const std::size_t free_bytes = arena->free_bytes;
                if (free_bytes >= wire_free_run_min_gap ||
                    (emission == XWireEmission::automatic && wire_prefers_compact(used, free_bytes)))
                    return false;
            } else if (arena->free_bytes >= wire_auto_compact_min_free) {
                return false;
            }
        } else if (emission == XWireEmission::zero_runs && used >= wire_zero_scan_min_payload) {
            return false;
        }
        // A message no longer than the previous one (a stream of similar
        // messages) is copied over the output's bytes; the output then
        // ends at `used`. Otherwise its storage must already hold it.
        const bool overwrite = used <= out.size();
        if (!overwrite && used > out.capacity()) return false;
        // The sender's own state, checked again per message: the arena
        // header is intact and `out` is not this buffer's storage. Off by
        // default (save_into_general, the path of every larger save, keeps
        // both checks).
        if constexpr (detail::save_self_check) {
#if XOFFSET_NO_EXCEPTIONS
            if (arena->magic != XBufferCore::image_magic || used < XBufferCore::root_at || used > source.get_size())
                return false;
            if (out.capacity() == (std::numeric_limits<std::size_t>::max)() ||
                verified_paths_intersect(&out, sizeof(out), source.get_address(), source.get_size()) ||
                verified_paths_intersect(out.data(), out.capacity() + 1, source.get_address(), source.get_size()))
                return false;
#else
            if (arena->magic != XBufferCore::image_magic || used < XBufferCore::root_at || used > source.get_size())
                XOFFSET_THROW(XException(XErrc::invalid_payload_header, "verified paths: payload header mismatch"));
            save_check_alias(out, source);
#endif
        }
        // The wire is the image: one copy into the output's storage.
        if (overwrite) {
            // Shortened first, so the copy is the last access (nothing of
            // the string is read again after it).
            out.erase(used);
            std::memcpy(out.data(), image, used);
            return true;
        }
        // The copy reads one frame object, so the operation is a single
        // pointer wherever the string's resize_and_overwrite is compiled.
#if defined(__cpp_lib_string_resize_and_overwrite) && __cpp_lib_string_resize_and_overwrite >= 202110L
        struct SmallWire {
            const char* image;
            std::size_t size;
        } const wire{image, used};
        out.resize_and_overwrite(used, [w = &wire](char* destination, std::size_t) noexcept {
            std::memcpy(destination, w->image, w->size);
            return w->size;
        });
#else
        out.assign(image, used);
#endif
        return true;
    }

    // The automatic emission of a buffer whose spare watch holds heads
    // (save_into's small path): the watched spare counts with the free bytes
    // (watched_spare_bytes, read only when the free bytes alone keep the
    // image), from wire_spare_scan_min used bytes the root's own spare too
    // (root_spare_compact), and a churned image goes compact as for any
    // buffer. An image that stays the image takes the band copy; false:
    // save_into_general sends it (the free bytes alone keep it there).
    template<class T>
    XOFFSET_DETAIL_NOINLINE vstatus VerifiedPathsAccess::save_watched_into_v(XBufferCore& source, std::string& out,
                                                                             bool& handled) {
        if constexpr (compact_direct_supported<T>()) {
            if (!source.free_table_complete()) [[unlikely]] {
                XWireHeader unused{};
                XOFFSET_VTRY(header_v<T>(source, unused));
            }
            const auto* arena = source.arena();
            if (arena && (wire_prefers_compact(arena->used_end, arena->free_bytes) ||
                          wire_prefers_compact(arena->used_end, arena->free_bytes + source.watched_spare_bytes()) ||
                          root_spare_compact<T>(source, arena->used_end, arena->free_bytes))) {
                constexpr auto slack_div = XCompactOptions{}.slack_div;
                if (!try_save_compact_into<T>(source, out, slack_div))
                    XOFFSET_VTRY(save_compact_into_v<T>(source, out, XCompactOptions{}));
                handled = true;
                return vok();
            }
        }
        handled = save_small_into<T, true>(source, out, XWireEmission::automatic);
        return vok();
    }

    template<class T>
    XOFFSET_DETAIL_NOINLINE bool VerifiedPathsAccess::save_watched_into(XBufferCore& source, std::string& out) {
        bool handled = false;
        XOFFSET_VREQUIRE(save_watched_into_v<T>(source, out, handled));
        return handled;
    }

    // Large explicit zero-run saves. The ordinary dense and automatic paths
    // do not sample the image or allocate a second string.
    template<class T>
    XOFFSET_DETAIL_NOINLINE vstatus VerifiedPathsAccess::save_zero_into_v(XBufferCore& source, std::string& out) {
        const auto token = identity(source);
        XBufferCore* current = nullptr;
        XWireHeader header{};
        auto resolve = [&]() -> vstatus {
            XOFFSET_VTRY(owner_v(token, current));
            XOFFSET_VTRY(save_check_alias_v(out, *current));
            return header_v<T>(*current, header);
        };
        XOFFSET_VTRY(resolve());
        const auto initial = header;
        const auto used = static_cast<std::size_t>(initial.used_bytes);
        auto image = [&]() { return static_cast<const char*>(current->get_address()); };
        if (out.capacity() >= used) {
#if !defined(__cpp_lib_string_resize_and_overwrite) || __cpp_lib_string_resize_and_overwrite < 202110L
            if (out.size() < used) {
                write_zero_wire_reused_cxx20(out, header, image());
                return vok();
            }
#endif
            (void)write_zero_wire_reserved(out, header, image());
            return vok();
        }
        std::size_t needed;
        if (out.capacity() >= sizeof(header)) {
            needed = try_reuse_zero_wire(out, header, image());
            if (needed <= out.capacity()) return vok();
        } else {
            needed = first_zero_wire_reservation(image(), used);
        }
        // Growing a private string preserves the previous output on an allocation
        // failure or owner change. A scalar edit can change sparsity without
        // changing used_bytes, so the encoder checks its actual capacity every time.
        std::string staged;
        auto recheck = [&]() -> vstatus {
            XOFFSET_VTRY(resolve());
            if (header.used_bytes != initial.used_bytes || header.free_dir != initial.free_dir ||
                header.free_bytes != initial.free_bytes)
                XOFFSET_VFAIL(XException, XErrc::invalid_state, "save_verified_into: source changed while reserving output");
            return vok();
        };
        for (unsigned attempt = 0; ; ++attempt) {
            if (needed > staged.max_size())
                XOFFSET_VFAIL_STD(std::length_error, XErrc::length_error, "save_verified_into: output exceeds string limit");
#if XOFFSET_NO_EXCEPTIONS
            staged.reserve(needed);
#else
            try {
                staged.reserve(needed);
            } catch (const std::bad_alloc&) {
                if (attempt != 0 || out.capacity() >= sizeof(header)) throw;
                XOFFSET_VTRY(recheck());
                // A sampled reservation can exceed an allocator's budget even
                // when the actual wire fits. Retry only for a smaller exact size.
                const auto exact = scan_wire_zero_runs(image(), used, [](std::size_t, const auto&) {});
                if (exact.bytes >= needed) throw;
                staged.reserve(exact.bytes);
            }
#endif
            XOFFSET_VTRY(recheck());
            needed = write_zero_wire_reserved(staged, header, image());
            if (needed <= staged.capacity()) break;
            // A second miss requires an intervening edit. The dense upper bound
            // guarantees that the next attempt fits for any values of this shape.
            if (attempt != 0) needed = used;
        }
        if (staged.capacity() > 256 && staged.size() < staged.capacity() / 2u) {
            staged.shrink_to_fit();
            XOFFSET_VTRY(recheck());
        }
        out.swap(staged);
        return vok();
    }

    template<class T>
    XOFFSET_DETAIL_NOINLINE vstatus VerifiedPathsAccess::save_into_general_v(XBufferCore& source, std::string& out,
                                                                             XSaveOptions options) {
        // An empty buffer (moved from, or never given content) has no image
        // and no owner to resolve: refused as save_verified refuses it.
        if (!source.arena()) [[unlikely]]
            XOFFSET_VFAIL(XException, XErrc::no_root, "save_verified_into<T>(): no root object of requested type");
        if (options.emission == XWireEmission::zero_runs && source.arena()->used_end >= wire_zero_scan_min_payload)
            return save_zero_into_v<T>(source, out);
        // 512 or more free bytes that still go as the image (below the
        // compact share, below one run): the small path's copy.
        if ((options.emission == XWireEmission::automatic || options.emission == XWireEmission::free_runs) &&
            save_small_into<T, true>(source, out, options.emission))
            return vok();
        // automatic: a churned image goes compact, decided from the header's
        // free bytes (an incomplete free state is recomputed first, as
        // save_verified does; from wire_spare_scan_min used bytes a T root
        // is then sent as save_into's small path sends it, by
        // save_root_spare_into); anything else as with free_runs.
        if (options.emission == XWireEmission::automatic) {
            if constexpr (compact_direct_supported<T>()) {
                if (!source.free_table_complete()) [[unlikely]] {
                    XWireHeader unused{};
                    XOFFSET_VTRY(header_v<T>(source, unused));
                    if constexpr (root_spare_scanned<T>()) {
                        const auto* arena = source.arena();
                        if (arena && arena->used_end >= wire_spare_scan_min && source.template root_is<T>()) {
                            bool handled = false;
                            XOFFSET_VTRY(save_root_spare_into_v<T>(source, out, handled));
                            return vok();
                        }
                    }
                }
                const auto* arena = source.arena();
                if (arena && wire_prefers_compact(arena->used_end, arena->free_bytes)) {
                    constexpr auto slack_div = XCompactOptions{}.slack_div;
                    if (try_save_compact_into<T>(source, out, slack_div)) return vok();
                    return save_compact_into_v<T>(source, out, XCompactOptions{});
                }
            }
            options.emission = XWireEmission::free_runs;
        }
        return save_image_into_v<T>(source, out, options.emission);
    }

    // Both value-returning and reused-output saves reserve before copying the
    // image. The source is resolved again after preparation and reservation.
    template<class T>
    XOFFSET_DETAIL_NOINLINE vstatus VerifiedPathsAccess::save_image_into_v(XBufferCore& source, std::string& out,
                                                                           XWireEmission emission) {
        auto check_alias = [&](XBufferCore& candidate) XOFFSET_DETAIL_LAMBDA_INLINE -> vstatus {
            return save_check_alias_v(out, candidate);
        };
        // A shared record is an identity, not a mapping pin. Resolve it after
        // reserve/new_handler; a moved owner may even be a plain XBufferCore.
        const auto token = identity(source);
        XBufferCore* current = nullptr;
        XOFFSET_VTRY(owner_v(token, current));
        XOFFSET_VTRY(check_alias(*current));
        // Host allocations (the free-run list, reserve) are the callback
        // boundaries: the owner is re-resolved after them, and the source
        // must be unchanged when the wire is written. A reused output that
        // already holds the image (which bounds every emission) needs no
        // reserve, so the source is examined once.
        auto size_of = [&](const XWireHeader& h, const WireGaps& g) {
            return emission == XWireEmission::zero_runs ? std::size_t(h.used_bytes)
                                                        : wire_free_run_size(h.used_bytes, g);
        };
        auto gaps_of = [&](const XBufferCore& core, std::uint64_t used) {
            return emission == XWireEmission::free_runs ? wire_free_runs(core, used) : WireGaps{};
        };
        auto same_holes = [](const XWireHeader& a, const XWireHeader& b) {
            return a.used_bytes == b.used_bytes && a.free_dir == b.free_dir && a.free_bytes == b.free_bytes;
        };
        XWireHeader final_header{};
        WireGaps gaps;
        std::size_t final_size = 0;
        const auto* arena = current->arena();
        if (arena && current->free_table_complete() && arena->used_end >= XWIRE_PAYLOAD_BEGIN &&
            arena->used_end <= out.capacity()) {
            const auto before = arena->used_end;
            const auto before_dir = arena->free_dir, before_bytes = arena->free_bytes;
            gaps = gaps_of(*current, before);
            XOFFSET_VTRY(owner_v(token, current));
            XOFFSET_VTRY(check_alias(*current));
            XOFFSET_VTRY(header_v<T>(*current, final_header));
            if (final_header.used_bytes != before || final_header.free_dir != before_dir ||
                final_header.free_bytes != before_bytes)
                XOFFSET_VFAIL(XException, XErrc::invalid_state,
                              "save_verified_into: source changed while preparing the output");
            final_size = size_of(final_header, gaps);
        }
        if (final_size == 0 || final_size > out.capacity()) {
            XWireHeader initial{};
            XOFFSET_VTRY(header_v<T>(*current, initial));
            gaps = gaps_of(*current, initial.used_bytes);
            const auto prepared_size = size_of(initial, gaps);
            if (prepared_size > out.max_size())
                XOFFSET_VFAIL_STD(std::length_error, XErrc::length_error,
                                  "save_verified_into: output size exceeds string limit");
            out.reserve(prepared_size);
            XOFFSET_VTRY(owner_v(token, current));
            XOFFSET_VTRY(check_alias(*current));
            XOFFSET_VTRY(header_v<T>(*current, final_header));
            final_size = size_of(final_header, gaps);
            if (final_size > out.capacity() || final_size != prepared_size || !same_holes(initial, final_header))
                XOFFSET_VFAIL(XException, XErrc::invalid_state,
                              "save_verified_into: source changed beyond prepared output capacity");
        }
        const auto* base = static_cast<const char*>(current->get_address());
#if defined(__cpp_lib_string_resize_and_overwrite) && __cpp_lib_string_resize_and_overwrite >= 202110L
        // Supported string implementation must honor its existing reserved
        // capacity. No host allocation or user callback may occur in this copy.
        out.resize_and_overwrite(final_size, [&](char* destination, std::size_t) noexcept {
            return write_wire(destination, final_header, base, emission, gaps);
        });
#else
        write_wire_string_cxx20(out, final_size, final_header, base, emission, gaps);
#endif
        return vok();
    }

    template<class T>
    XOFFSET_DETAIL_NOINLINE void VerifiedPathsAccess::save_into_general(XBufferCore& source, std::string& out,
                                                                        XSaveOptions options) {
        XOFFSET_VREQUIRE(save_into_general_v<T>(source, out, options));
    }
}

namespace detail {
    // ---- save_compact: canonical wire by direct traversal ----------------
    // Canonical layout: image header, root at offset 40, then every block in
    // validation (pre)order, each starting where the previous one ends:
    // capacity == size, strings of at most 10 bytes inline, empty containers
    // without storage, no holes. This is the layout XCompactor builds, written
    // straight from the source graph into the output string.
    template <class U> consteval bool compact_has_heads();
    template <class U> consteval bool compact_direct_supported();

    template <class U, std::size_t N = 0>
    consteval bool compact_members_have_heads() {
        if constexpr (N >= schema::member_count_v<U>) {
            return false;
        } else {
            using member = schema::member_t<U, N>;
            using M = typename member::type;
            return compact_has_heads<M>() || compact_members_have_heads<U, N + 1>();
        }
    }
    template <class U, std::size_t N = 0>
    consteval bool compact_members_supported() {
        if constexpr (N >= schema::member_count_v<U>) {
            return true;
        } else {
            using member = schema::member_t<U, N>;
            using M = typename member::type;
            return compact_direct_supported<M>() && compact_members_supported<U, N + 1>();
        }
    }
    template <class U> consteval bool compact_has_heads() {
        using C = std::remove_cv_t<U>;
        if constexpr (is_fixed_string_v<C> || is_fixed_vector_v<C>) return true;
        else if constexpr (std::is_array_v<C>) return compact_has_heads<std::remove_all_extents_t<C>>();
        else if constexpr (std::is_class_v<C>) return compact_members_have_heads<C>(); // admitted: no bases
        else return false;
    }
    // Blocks are 8-aligned and padded to 8, so canonical packing needs every
    // stored type to be at most 8-aligned (wire admission already requires it).
    template <class U> consteval bool compact_direct_supported() {
        using C = std::remove_cv_t<U>;
        if constexpr (alignof(C) > 8) return false;
        else if constexpr (is_fixed_string_v<C>) return true;
        else if constexpr (is_fixed_vector_v<C>) return compact_direct_supported<typename C::value_type>();
        else if constexpr (std::is_array_v<C>) return compact_direct_supported<std::remove_all_extents_t<C>>();
        else if constexpr (std::is_class_v<C>) return compact_members_supported<C>();
        else return true;
    }

    // The head writers of DirectWriter (below), the one place the canonical
    // head layout is written: a 12-byte container head at payload offset
    // `at` (data_delta is relative to the head's own address), and the inline
    // form of a string of 1..inline_max bytes (store_inline: bytes 0..10 the
    // characters then zeros, byte 11 = 0x80 | length). Both write two words
    // built in registers (little-endian): a head assembled in a stack array
    // and copied out is read back across smaller stores, a store-forwarding
    // stall per head.
    XOFFSET_DETAIL_INLINE void write_container_head(char* base, std::size_t at, std::int32_t data_delta,
                                                         std::uint32_t size, std::uint32_t capacity) noexcept {
        const std::uint64_t low = std::uint64_t(static_cast<std::uint32_t>(data_delta)) | (std::uint64_t(size) << 32);
        std::memcpy(base + at, &low, 8);
        std::memcpy(base + at + 8, &capacity, 4);
    }
    XOFFSET_DETAIL_INLINE void write_inline_string(char* base, std::size_t at, const char* text,
                                                        std::uint32_t n) noexcept {
        std::uint64_t low;
        std::uint32_t high;
        fixed_detail::inline_string_words(text, n, low, high);
        std::memcpy(base + at, &low, 8);
        std::memcpy(base + at + 8, &high, 4);
    }

    // Capacity given to a vector of n elements (strings stay tight).
    template <class E>
    XOFFSET_DETAIL_INLINE std::uint32_t compact_capacity(std::uint32_t n, std::uint32_t slack_div) noexcept {
        if constexpr (std::is_same_v<std::remove_cv_t<E>, char>) return n;
        if (slack_div == 0 || n < 8u) return n;
        const auto cap = std::uint64_t(n) + n / slack_div + 1u;
        return cap > (std::numeric_limits<std::uint32_t>::max)() ? n : static_cast<std::uint32_t>(cap);
    }

    // Measures the canonical payload: walks the source and advances the
    // cursor over every block the writer would place, without writing.
    struct CompactMeasure {
        std::size_t cursor;      // next block offset
        std::size_t limit;       // payload limit
        std::uint32_t slack_div; // XCompactOptions::slack_div
        bool overflow = false;   // the source graph did not fit (corrupted source)
        template<class E>
        XOFFSET_DETAIL_INLINE std::uint32_t capacity_for(std::uint32_t n) const noexcept {
            return compact_capacity<E>(n, slack_div);
        }

        // Advances over a block of `bytes` (padded to 8).
        bool block(std::size_t bytes) noexcept {
            const auto padded = (bytes + 7u) & ~std::size_t(7u);
            if (overflow || padded > limit - cursor) { overflow = true; return false; }
            cursor += padded;
            return true;
        }
    };
    struct CompactPacketRange {
        std::uintptr_t first;
        std::uintptr_t last; // inclusive for a nonempty packet

        static CompactPacketRange from(const void* p, std::size_t n) noexcept {
            const auto start = reinterpret_cast<std::uintptr_t>(p);
            return {start, start + (n - 1)}; // n is nonzero, in a live allocation
        }
        bool overlaps(const void* ptr, std::size_t bytes) const noexcept {
            const auto p = reinterpret_cast<std::uintptr_t>(ptr);
            return bytes != 0 && ((p <= last) & ((p >= first) | (first - p < bytes)));
        }
        bool outside_arenas() const noexcept {
            // A nonzero directory entry covers a whole granule reserved by XOffset.
            // Only prove separation for a single addressable, unregistered granule.
            return (last >> OwnerMap::address_bits) == 0 && ((first ^ last) >> OwnerMap::granule_shift) == 0 &&
                   OwnerMap::entry(first) == 0;
        }
        template<class M>
        bool may_share_image(const XAssign<M>& assignment) const noexcept {
            if constexpr (!compact_has_heads<M>()) return false;
            // Every byte read through a valid container belongs to the image
            // holding its head. Two bytes in that image are < MAX_PAYLOAD apart.
            const auto p = reinterpret_cast<std::uintptr_t>(assignment.source);
            if (p < first) return first - p < XBufferCore::MAX_PAYLOAD;
            return p <= last || p - last < XBufferCore::MAX_PAYLOAD;
        }
    };

    template<bool Tight, bool CheckSources>
    struct CompactSpanMeasure : CompactMeasure {
        CompactPacketRange out;
        bool aliases = false;

        template<class E>
        XOFFSET_DETAIL_INLINE std::uint32_t capacity_for(std::uint32_t n) const noexcept {
            if constexpr (Tight) return n;
            else return CompactMeasure::capacity_for<E>(n);
        }
        void reads(const void* src, std::size_t bytes) noexcept requires CheckSources {
            const auto p = reinterpret_cast<std::uintptr_t>(src);
            // The reader supplies a nonempty block. Subtraction also works
            // for an input block whose last address is the last addressable byte.
            aliases |= (p <= out.last) & ((p >= out.first) | (out.first - p < bytes));
        }
    };
    struct CompactStringStorage {
        CompactPacketRange object, characters;
        bool overlaps(const void* p, std::size_t n) const noexcept {
            return object.overlaps(p, n) || characters.overlaps(p, n);
        }
    };
    struct CompactStringInputMeasure : CompactMeasure {
        CompactStringStorage out;
        bool aliases = false;
        void reads(const void* p, std::size_t n) noexcept { aliases |= out.overlaps(p, n); }
    };
    static_assert(offsetof(XString, data_delta) == 0 && offsetof(XString, size_) == 4 &&
                  offsetof(XString, capacity_) == 8 && sizeof(XString) == 12);
    static_assert(offsetof(XVectorCore<int>, data_delta) == 0 && offsetof(XVectorCore<int>, size_) == 4 &&
                  offsetof(XVectorCore<int>, capacity_) == 8 && sizeof(XVectorCore<int>) == 12);

    // Measures the subtree of the source value `src`.
    template <class U, class W>
    void compact_value(const U& src, W& w) noexcept;

    template <class W>
    inline void compact_string(const XString& src, W& w) noexcept {
        const auto n = src.size();
        if constexpr (requires { w.reads(&src, std::size_t{}); }) {
            const auto bytes = n <= XString::inline_max ? std::size_t(n) : (std::size_t(n) + 8u) & ~std::size_t(7u);
            if (bytes != 0) w.reads(src.view().data(), bytes);
        }
        if (n > XString::inline_max) w.block(std::size_t(n) + 1u);
    }

    template <class E, class W>
    void compact_vector(const XVectorCore<E>& src, W& w) noexcept {
        const auto n = src.size_;
        if (n == 0) return;
        if constexpr (requires { w.reads(&src, std::size_t{}); })
            w.reads(src.data(), (std::size_t(n) * sizeof(E) + 7u) & ~std::size_t(7u));
        if (!w.block(std::size_t(w.template capacity_for<E>(n)) * sizeof(E))) return;
        if constexpr (compact_has_heads<E>()) {
            const E* elements = src.data();
            for (std::uint32_t i = 0; i < n; ++i) compact_value(elements[i], w);
        }
    }

    template <class U, std::size_t N, class W>
    void compact_member_at(const U& src, W& w) noexcept {
        using member = schema::member_t<U, N>;
        using M = typename member::type;
        if constexpr (compact_has_heads<M>())
            compact_value(member::get(src), w);
    }

    template <class U, class W>
    void compact_value(const U& src, W& w) noexcept {
        using C = std::remove_cv_t<U>;
        if constexpr (!compact_has_heads<C>()) {
            return;
        } else if constexpr (is_fixed_string_v<C>) {
            compact_string(static_cast<const XString&>(src), w);
        } else if constexpr (is_fixed_vector_v<C>) {
            compact_vector(static_cast<const XVectorCore<typename C::value_type>&>(src), w);
        } else if constexpr (std::is_array_v<C>) {
            for (std::size_t i = 0; i < std::extent_v<C>; ++i) compact_value(src[i], w);
        } else {
            static_for<schema::member_count_v<C>>([&](auto index) {
                compact_member_at<C, decltype(index)::value>(src, w);
            });
        }
    }

    template <class T>
    constexpr std::size_t compact_root_end() noexcept {
        return sizeof(XBufferCore::arena_header) + ((sizeof(T) + 7u) & ~std::size_t(7u));
    }

    // Payload bytes of the compact wire of `root`, or 0 if it exceeds `limit`.
    template <class T>
    std::size_t measure_compact(const T& root, std::size_t limit, std::uint32_t slack_div) noexcept {
        if (limit < compact_root_end<T>()) return 0;
        CompactMeasure w{compact_root_end<T>(), limit, slack_div};
        compact_value(root, w);
        return w.overflow ? 0 : w.cursor;
    }

    // ---- Spare capacity of the root's own containers (automatic emission) ----
    // The vector, map and set heads that lie inside the root object: its
    // members, records held by value, fixed arrays; not the heads inside
    // container elements, and no string. Their positions are known at
    // compile time, so reading them needs no hook and no state.
    template <class U> consteval std::size_t root_head_count();
    template <class U, std::size_t N = 0>
    consteval std::size_t root_member_head_count() {
        if constexpr (N >= schema::member_count_v<U>) {
            return 0;
        } else {
            using member = schema::member_t<U, N>;
            return root_head_count<typename member::type>() + root_member_head_count<U, N + 1>();
        }
    }
    template <class U> consteval std::size_t root_head_count() {
        using C = std::remove_cv_t<U>;
        if constexpr (!compact_has_heads<C>() || is_fixed_string_v<C>) return 0;
        else if constexpr (is_fixed_vector_v<C>) return 1;
        else if constexpr (std::is_array_v<C>) return std::extent_v<C> * root_head_count<std::remove_extent_t<C>>();
        else return root_member_head_count<C>(); // admitted: no bases
    }
    // The automatic emission reads T's heads: save_compact admits T, and T
    // holds at least one head and at most wire_spare_scan_max_heads.
    template <class T> consteval bool root_spare_scanned() {
        if constexpr (!compact_direct_supported<T>()) return false;
        else return root_head_count<T>() != 0 && root_head_count<T>() <= wire_spare_scan_max_heads;
    }

    // The bytes the compact wire does not send of the heads in `src` (see
    // root_head_count): capacity - size - (size / 8 + 1) elements each, the
    // compact wire keeping size / 8 + 1 spare elements (compact_capacity),
    // signed, so that a vector filled to capacity counts the slack the
    // compact wire adds to it. Two loads per head.
    template <class U>
    XOFFSET_DETAIL_INLINE std::int64_t root_spare_value(const U& src) noexcept {
        using C = std::remove_cv_t<U>;
        if constexpr (!compact_has_heads<C>() || is_fixed_string_v<C>) {
            return 0;
        } else if constexpr (is_fixed_vector_v<C>) {
            using E = typename C::value_type;
            static_assert(XCompactOptions{}.slack_div == 8);
            const auto& v = static_cast<const XVectorCore<E>&>(src);
            const std::int64_t n = v.size_;
            const std::int64_t kept = std::is_same_v<std::remove_cv_t<E>, char> ? n : n + (n >> 3) + 1;
            return (std::int64_t(v.capacity_) - kept) * std::int64_t(sizeof(E));
        } else if constexpr (std::is_array_v<C>) {
            std::int64_t total = 0;
            for (std::size_t i = 0; i < std::extent_v<C>; ++i) total += root_spare_value(src[i]);
            return total;
        } else {
            return [&]<std::size_t... I>(std::index_sequence<I...>) XOFFSET_DETAIL_LAMBDA_INLINE {
                return (std::int64_t(0) + ... + root_spare_value(schema::member_t<C, I>::get(src)));
            }(std::make_index_sequence<schema::member_count_v<C>>{});
        }
    }

    // root_spare_compact's test, for a source whose root is T's: the dead
    // bytes are the free bytes, the root's own spare and `watched_outside`
    // (the watched heads outside the root object).
    template <class T>
    XOFFSET_DETAIL_INLINE bool root_spare_prefers_compact(XBufferCore& source, std::uint64_t used,
                                                          std::uint64_t free_bytes,
                                                          std::uint64_t watched_outside) noexcept {
        const std::int64_t dead =
            std::int64_t(free_bytes + watched_outside) + root_spare_value(*image_root<T>(source));
        return dead > 0 && wire_prefers_compact(used, std::uint64_t(dead));
    }

    // The last step of the automatic emission's choice (the free bytes and
    // the watched heads alone keep the image): from wire_spare_scan_min used
    // bytes, for a T root whose heads are read (root_spare_scanned), the
    // dead bytes are the free bytes, the root's own spare and the spare of
    // the watched heads outside the root object (as watched_spare_bytes
    // last read them).
    template <class T>
    XOFFSET_DETAIL_INLINE bool root_spare_compact(XBufferCore& source, std::uint64_t used,
                                                  std::uint64_t free_bytes) noexcept {
        if constexpr (root_spare_scanned<T>()) {
            if (used >= wire_spare_scan_min && source.template root_is<T>()) {
                const std::uint64_t watched =
                    source.spare_watched() ? source.watched_spare_outside(XBufferCore::root_at + sizeof(T)) : 0;
                return root_spare_prefers_compact<T>(source, used, free_bytes, watched);
            }
        }
        return false;
    }

    // The automatic emission's choice for a source with a complete free
    // state: compact when its dead bytes reach the compact share
    // (wire_prefers_compact), tried in this order:
    //   1. the free bytes of the header;
    //   2. with watched heads, the free bytes and their spare (spare watch);
    //   3. root_spare_compact.
    // Otherwise the image.
    template<class T>
    XOFFSET_DETAIL_INLINE bool auto_compact_choice(XBufferCore& source) noexcept {
        const auto* arena = source.arena();
        if (!arena) return false;
        const std::uint64_t used = arena->used_end, free_bytes = arena->free_bytes;
        return wire_prefers_compact(used, free_bytes) ||
               (source.spare_watched() && wire_prefers_compact(used, free_bytes + source.watched_spare_bytes())) ||
               root_spare_compact<T>(source, used, free_bytes);
    }
    template<class T>
    XOFFSET_DETAIL_NOINLINE bool VerifiedPathsAccess::auto_compact(XBufferCore& source) {
        return auto_compact_choice<T>(source);
    }

    // The automatic emission from wire_spare_scan_min used bytes of a T
    // root (root_spare_scanned) with a complete free state (save_into's
    // small path, without watched heads; save_into_general after
    // recomputing the free state): compact when auto_compact_choice says
    // so, else the image as free_runs sends it (the small path's copy when
    // it can). Always sends; true for save_small_into's return.
    template<class T>
    XOFFSET_DETAIL_NOINLINE vstatus VerifiedPathsAccess::save_root_spare_into_v(XBufferCore& source, std::string& out,
                                                                                bool& handled) {
        if (auto_compact_choice<T>(source)) {
            constexpr auto slack_div = XCompactOptions{}.slack_div;
            if (!try_save_compact_into<T>(source, out, slack_div))
                XOFFSET_VTRY(save_compact_into_v<T>(source, out, XCompactOptions{}));
        } else if (!save_small_into<T, true>(source, out, XWireEmission::free_runs)) {
            XOFFSET_VTRY(save_into_general_v<T>(source, out, XSaveOptions{XWireEmission::free_runs}));
        }
        handled = true;
        return vok();
    }

    template<class T>
    XOFFSET_DETAIL_NOINLINE bool VerifiedPathsAccess::save_root_spare_into(XBufferCore& source, std::string& out) {
        bool handled = false;
        XOFFSET_VREQUIRE(save_root_spare_into_v<T>(source, out, handled));
        return handled;
    }
}

namespace detail {
    // ---- direct writer: the write pass of save_compact, write-only ------
    // Writes the canonical layout (see above) that CompactMeasure measures:
    // one 12-byte store per head, small blocks copied in 8-byte words.
    // Plain: capacity == size (slack_div == 0), decided once per save.
    // Offsets (cursor, limit, `at`) count from `base`, the first payload byte
    // on the wire after the header (offset 40); heads hold differences of offsets, so
    // they come out as in the payload.
    template <bool Plain>
    struct DirectWriter {
        char* base;
        std::size_t cursor;
        std::size_t limit;
        std::uint32_t slack_div;
        bool overflow = false;
        template <class E>
        XOFFSET_DETAIL_INLINE std::uint32_t capacity_for(std::uint32_t n) const noexcept {
            if constexpr (Plain) return n;
            else return compact_capacity<E>(n, slack_div);
        }
        // Reserves `padded` bytes (a multiple of 8); false on overflow.
        XOFFSET_DETAIL_INLINE bool take(std::size_t padded, std::size_t& at) noexcept {
            if (padded > limit - cursor) [[unlikely]] { overflow = true; return false; }
            at = cursor;
            cursor += padded;
            return true;
        }
    };
    template <class W> inline constexpr bool is_direct_writer_v = false;
    template <bool P> inline constexpr bool is_direct_writer_v<DirectWriter<P>> = true;

    // Copies n bytes (a multiple of 8, at least 8): up to 64 bytes as two
    // to four moves of 8 or 16 bytes from each end (they may overlap), so a
    // block's copy is a few moves without a call; memcpy above.
    struct DirectPair {
        std::uint64_t a, b;
    };
    XOFFSET_DETAIL_INLINE void direct_copy_words(char* dst, const char* src, std::size_t n) noexcept {
        if (n <= 16) {
            std::uint64_t x, y;
            std::memcpy(&x, src, 8);
            std::memcpy(&y, src + n - 8, 8);
            std::memcpy(dst, &x, 8);
            std::memcpy(dst + n - 8, &y, 8);
        } else if (n <= 32) {
            DirectPair x, y;
            std::memcpy(&x, src, 16);
            std::memcpy(&y, src + n - 16, 16);
            std::memcpy(dst, &x, 16);
            std::memcpy(dst + n - 16, &y, 16);
        } else if (n <= 64) {
            DirectPair x0, x1, y0, y1;
            std::memcpy(&x0, src, 16);
            std::memcpy(&x1, src + 16, 16);
            std::memcpy(&y0, src + n - 32, 16);
            std::memcpy(&y1, src + n - 16, 16);
            std::memcpy(dst, &x0, 16);
            std::memcpy(dst + 16, &x1, 16);
            std::memcpy(dst + n - 32, &y0, 16);
            std::memcpy(dst + n - 16, &y1, 16);
        } else {
            std::memcpy(dst, src, n);
        }
    }
    // Zeroes n bytes (a multiple of 8, 0 included) the same way.
    XOFFSET_DETAIL_INLINE void direct_zero_words(char* dst, std::size_t n) noexcept {
        const DirectPair zero{};
        if (n == 0) return;
        if (n <= 16) {
            std::memcpy(dst, &zero.a, 8);
            std::memcpy(dst + n - 8, &zero.a, 8);
        } else if (n <= 32) {
            std::memcpy(dst, &zero, 16);
            std::memcpy(dst + n - 16, &zero, 16);
        } else if (n <= 64) {
            std::memcpy(dst, &zero, 16);
            std::memcpy(dst + 16, &zero, 16);
            std::memcpy(dst + n - 32, &zero, 16);
            std::memcpy(dst + n - 16, &zero, 16);
        } else {
            std::memset(dst, 0, n);
        }
    }

    // Every trailing 12-byte container head is written in full by direct_value.
    // Copy only the prefix before those heads. Tail padding or any other field
    // ends the suffix, preserving all original non-head bytes and padding.
    template<class T, std::size_t I = 0>
    consteval std::size_t compact_copy_prefix(std::size_t end = sizeof(T)) {
        if constexpr (is_fixed_string_v<T> || is_fixed_vector_v<T>) {
            return sizeof(T) == sizeof(XString) ? 0 : end;
        } else if constexpr (std::is_class_v<T>) {
            constexpr auto count = schema::member_count_v<T>;
            if constexpr (I < count) {
                using member = schema::member_t<T, count - 1 - I>;
                using M = std::remove_cv_t<typename member::type>;
                if constexpr ((is_fixed_string_v<M> || is_fixed_vector_v<M>) && sizeof(M) == sizeof(XString)) {
                    if (member::offset + sizeof(M) == end)
                        return compact_copy_prefix<T, I + 1>(member::offset);
                }
            }
        }
        return end;
    }

    template <class U, bool P>
    void direct_value(const U& src, std::size_t at, DirectWriter<P>& w) noexcept;

    template <class U, std::size_t N, bool P>
    void direct_member_at(const U& src, std::size_t at, DirectWriter<P>& w) noexcept {
        using member = schema::member_t<U, N>;
        using M = typename member::type;
        if constexpr (compact_has_heads<M>())
            direct_value(member::get(src), at + member::offset, w);
    }

    template <bool P>
    XOFFSET_DETAIL_INLINE void direct_string(const XString& src, std::size_t at, DirectWriter<P>& w) noexcept {
        const auto text = src.view();
        const auto n = static_cast<std::uint32_t>(text.size());
        if (n == 0) { write_container_head(w.base, at, 0, 0, 0); return; }
        if (n <= XString::inline_max) { write_inline_string(w.base, at, text.data(), n); return; }
        // Block of n + 1 bytes padded to 8. The source block holds at least
        // that many bytes (capacity + 1 padded to 8, see block_bytes_of), so
        // it is copied in words and the bytes from n on are cleared
        // (little-endian, as store_inline).
        // The last word is taken from the source and stored after the copy
        // (not read back from the output just written).
        const std::size_t padded = (std::size_t(n) + 8u) & ~std::size_t(7u);
        std::size_t data;
        if (!w.take(padded, data)) return;
        char* dst = w.base + data;
        const char* from = text.data();
        const auto keep = n - (padded - 8u); // 0..7 bytes of the last word
        std::uint64_t last;
        std::memcpy(&last, from + padded - 8u, 8);
        last &= keep == 0 ? 0 : (~std::uint64_t(0) >> (64u - 8u * keep));
        direct_copy_words(dst, from, padded);
        std::memcpy(dst + padded - 8u, &last, 8);
        write_container_head(w.base, at, static_cast<std::int32_t>(data - at), n, n);
    }

    template <class E, bool P>
    XOFFSET_DETAIL_INLINE void direct_vector(const XVectorCore<E>& src, std::size_t at, DirectWriter<P>& w) noexcept {
        const auto n = src.size_;
        if (n == 0) { write_container_head(w.base, at, 0, 0, 0); return; }
        const auto cap = w.template capacity_for<E>(n);
        const std::size_t live = std::size_t(n) * sizeof(E);
        const std::size_t padded = (std::size_t(cap) * sizeof(E) + 7u) & ~std::size_t(7u);
        std::size_t data;
        if (!w.take(padded, data)) return;
        char* dst = w.base + data;
        const E* elements = src.data();
        const auto* from = reinterpret_cast<const char*>(elements);
        // The live bytes padded to 8 are in the source block (its capacity is
        // at least n; blocks are padded to 8): copied in words, the bytes
        // past `live` in the last word cleared (that word is taken from the
        // source), then spare capacity zeroed.
        const std::size_t words = (live + 7u) & ~std::size_t(7u);
        constexpr auto prefix = compact_copy_prefix<E>();
        // The fixup visits each element anyway. Copy a prefix of at most two
        // words on that visit when every remaining byte is a rewritten head.
        constexpr bool copy_prefix_per_element = prefix < sizeof(E) && prefix <= 16;
        if constexpr (copy_prefix_per_element) {
            if constexpr (sizeof(E) % 8u != 0) {
                if (words > live) std::memset(dst + live, 0, words - live);
            }
        } else {
            direct_copy_words(dst, from, words);
            if constexpr (sizeof(E) % 8u != 0) {
                if (const auto keep = live & 7u) { // live bytes of the last word
                    std::uint64_t last;
                    std::memcpy(&last, from + words - 8u, 8);
                    last &= ~std::uint64_t(0) >> (64u - 8u * keep);
                    std::memcpy(dst + words - 8u, &last, 8);
                }
            }
        }
        if constexpr (!P) direct_zero_words(dst + words, padded - words);
        write_container_head(w.base, at, static_cast<std::int32_t>(data - at), n, cap);
        if constexpr (compact_has_heads<E>()) {
            for (std::uint32_t i = 0; i < n; ++i) {
                const auto offset = std::size_t(i) * sizeof(E);
                if constexpr (copy_prefix_per_element && prefix != 0)
                    std::memcpy(dst + offset, from + offset, prefix);
                direct_value(elements[i], data + offset, w);
            }
        }
    }

    template <class U, bool P>
    void direct_value(const U& src, std::size_t at, DirectWriter<P>& w) noexcept {
        using C = std::remove_cv_t<U>;
        if constexpr (!compact_has_heads<C>()) {
            return;
        } else if constexpr (is_fixed_string_v<C>) {
            direct_string(static_cast<const XString&>(src), at, w);
        } else if constexpr (is_fixed_vector_v<C>) {
            direct_vector(static_cast<const XVectorCore<typename C::value_type>&>(src), at, w);
        } else if constexpr (std::is_array_v<C>) {
            using Elem = std::remove_extent_t<C>;
            for (std::size_t i = 0; i < std::extent_v<C>; ++i) direct_value(src[i], at + i * sizeof(Elem), w);
        } else {
            static_for<schema::member_count_v<C>>([&](auto index) {
                direct_member_at<C, decltype(index)::value>(src, at, w);
            });
        }
    }

    // Wire header of a canonical image of `used` bytes: no free block, no
    // extents.
    template <class T>
    XWireHeader compact_wire_header(std::size_t used) noexcept {
        return make_wire_header<T>(used);
    }
    // The same header written at `out`: a constant copied, then used_bytes
    // (a header built on the stack would be read back across smaller stores).
    template <class T>
    XOFFSET_DETAIL_INLINE void write_compact_wire_header(char* out, std::size_t used) noexcept {
        static constexpr XWireHeader proto = make_wire_header<T>(0);
        std::memcpy(out, &proto, sizeof(proto));
        const auto bytes = static_cast<std::uint32_t>(used);
        std::memcpy(out + offsetof(XWireHeader, used_bytes), &bytes, sizeof(bytes));
    }
}

namespace detail {
    // ---- save_compact with assignments: compose a wire from parts ---------
    // The wire of the root after `*target = *source` for every assignment,
    // written as save_compact would write it, without changing the root or
    // any source: the root's own bytes, except that each target takes the
    // source's bytes (implicit padding zeroed) and the source's subtree.
    template <class C, class... M>
    consteval bool compose_targets() {
        return (std::is_same_v<C, std::remove_cv_t<M>> || ...);
    }
    template <class C, class... M> consteval bool compose_descend();
    template <class C, std::size_t N, class... M>
    consteval bool compose_members_descend() {
        if constexpr (N >= schema::member_count_v<C>) {
            return false;
        } else {
            using member = schema::member_t<C, N>;
            using Mem0 = typename member::type;
            using Mem = std::remove_cv_t<Mem0>;
            return compose_targets<Mem, M...>() || compose_descend<Mem, M...>() ||
                   compose_members_descend<C, N + 1, M...>();
        }
    }
    // A subobject is visited when one of its subobjects may be a target.
    // Container elements are never visited: a target lies in the root's
    // inline bytes.
    template <class C, class... M>
    consteval bool compose_descend() {
        if constexpr (is_fixed_string_v<C> || is_fixed_vector_v<C> || std::is_scalar_v<C>) return false;
        else if constexpr (std::is_array_v<C>) {
            using E = std::remove_cv_t<std::remove_extent_t<C>>;
            return compose_targets<E, M...>() || compose_descend<E, M...>();
        } else if constexpr (std::is_class_v<C>) return compose_members_descend<C, 0, M...>();
        else return false;
    }

    template <class... M>
    struct ComposeSet {
        std::tuple<const XAssign<M>&...> items;
        template <class C> static consteval bool targets() { return compose_targets<C, M...>(); }
        template <class C> static consteval bool descend() { return compose_descend<C, M...>(); }
        // The source assigned to the subobject `at` (of type C), or null.
        template <class C>
        XOFFSET_DETAIL_INLINE const C* find(const C* at) const noexcept {
            const C* found = nullptr;
            std::apply([&](const auto&... a) {
                ([&] {
                    using A = std::remove_cvref_t<decltype(a)>;
                    if constexpr (std::is_same_v<std::remove_cv_t<typename A::value_type>, C>)
                        if (a.target == at) found = a.source;
                }(), ...);
            }, items);
            return found;
        }
        // Whether a target meets the n bytes at p (else p's subtree is
        // written as is).
        XOFFSET_DETAIL_INLINE bool meets(const void* p, std::size_t n) const noexcept {
            return std::apply([&](const auto&... a) {
                return (verified_paths_intersect(p, n, a.target, sizeof(*a.target)) || ...);
            }, items);
        }
    };

    // Offsets come from the same registered layout used to write the wire.
    // An inline array repeats its element layout. Check the one containing
    // the target; dynamic container elements are outside this layout.
    template<class U, class M>
    constexpr bool compact_member_at_offset(std::size_t offset) noexcept {
        using C = std::remove_cv_t<U>;
        if constexpr (std::is_same_v<C, std::remove_cv_t<M>>) {
            return offset == 0;
        } else if constexpr (!compose_descend<C, M>()) {
            return false;
        } else if constexpr (std::is_array_v<C>) {
            using E = std::remove_extent_t<C>;
            return offset < sizeof(C) && compact_member_at_offset<E, M>(offset % sizeof(E));
        } else {
            return [&]<std::size_t... I>(std::index_sequence<I...>) {
                return ((offset - schema::member_t<C, I>::offset < sizeof(typename schema::member_t<C, I>::type) &&
                         compact_member_at_offset<typename schema::member_t<C, I>::type, M>(
                             offset - schema::member_t<C, I>::offset)) || ...);
            }(std::make_index_sequence<schema::member_count_v<C>>{});
        }
    }

    template <class C>
    XOFFSET_DETAIL_INLINE void zero_padding_bytes(char* at) noexcept {
        if constexpr (std::is_class_v<C> || std::is_array_v<C>) {
            if constexpr (padding_ranges<C>.size() != 0)
                for (const auto& r : padding_ranges<C>)
                    for (std::size_t i = 0; i < r.count; ++i) std::memset(at + r.offset + i * r.stride, 0, r.bytes);
        }
    }

    // With a DirectWriter: writes the subobject `draft` (already copied to
    // writer offset `at`) composed. With a CompactMeasure: only measures.
    template <class U, class W, class Set>
    void compose_value(const U& draft, std::size_t at, W& w, const Set& set) noexcept;

    template <class U, std::size_t N, class W, class Set>
    void compose_member_at(const U& draft, std::size_t at, W& w, const Set& set) noexcept {
        using member = schema::member_t<U, N>;
        compose_value(member::get(draft), at + member::offset, w, set);
    }

    template <class U, class W, class Set>
    void compose_value(const U& draft, std::size_t at, W& w, const Set& set) noexcept {
        using C = std::remove_cv_t<U>;
        if constexpr (Set::template targets<C>()) {
            if (const C* source = set.find(&draft)) {
                if constexpr (is_direct_writer_v<W>) {
                    std::memcpy(w.base + at, static_cast<const void*>(source), sizeof(C));
                    zero_padding_bytes<C>(w.base + at);
                    direct_value(*source, at, w);
                } else {
                    compact_value(*source, w);
                }
                return;
            }
        }
        if constexpr (Set::template descend<C>()) {
            if (set.meets(&draft, sizeof(C))) {
                if constexpr (std::is_array_v<C>) {
                    using E = std::remove_extent_t<C>;
                    for (std::size_t i = 0; i < std::extent_v<C>; ++i) compose_value(draft[i], at + i * sizeof(E), w, set);
                } else {
                    static_for<schema::member_count_v<C>>([&](auto index) {
                        compose_member_at<C, decltype(index)::value>(draft, at, w, set);
                    });
                }
                return;
            }
        }
        if constexpr (is_direct_writer_v<W>) direct_value(draft, at, w);
        else compact_value(draft, w);
    }

    template <class T, class... M>
    std::size_t measure_composed(const T& root, std::size_t limit, std::uint32_t slack_div, const ComposeSet<M...>& set) noexcept {
        if constexpr ((!compact_has_heads<M>() && ...)) {
            return measure_compact(root, limit, slack_div);
        } else {
            if (limit < compact_root_end<T>()) return 0;
            CompactMeasure w{compact_root_end<T>(), limit, slack_div};
            compose_value(root, sizeof(XBufferCore::arena_header), w, set);
            return w.overflow ? 0 : w.cursor;
        }
    }

    // Payload end limit of a compact wire written into `capacity` bytes.
    inline std::size_t compact_wire_limit(std::size_t capacity) noexcept {
        if (capacity <= sizeof(XWireHeader)) return 0;
        return (std::min)(capacity - sizeof(XWireHeader) + XWIRE_PAYLOAD_BEGIN,
                          std::size_t(XBufferCore::MAX_PAYLOAD));
    }

    // Writes the canonical wire of `root` (with the assignments of `set`)
    // into `out`, which holds at least `limit` bytes (sizeof(XWireHeader) is 40)
    // bytes; returns the bytes written, or 0 if the payload would end past
    // `limit`. No allocation.
    template <bool Plain, class T, class... M>
    std::size_t write_compact_wire(char* out, std::size_t limit, const T& root, std::uint32_t slack_div,
                                    const ComposeSet<M...>& set) noexcept {
        constexpr std::size_t root_bytes = compact_root_end<T>() - XWIRE_PAYLOAD_BEGIN;
        if (limit < compact_root_end<T>()) return 0;
        char* payload = out + sizeof(XWireHeader);
        DirectWriter<Plain> w{payload, root_bytes, limit - XWIRE_PAYLOAD_BEGIN, slack_div};
        constexpr auto prefix = compact_copy_prefix<T>();
        if constexpr (prefix != 0) std::memcpy(payload, static_cast<const void*>(&root), prefix);
        if (root_bytes != sizeof(T)) std::memset(payload + sizeof(T), 0, root_bytes - sizeof(T));
        if constexpr (sizeof...(M) != 0 && (!compact_has_heads<M>() && ...)) {
            // Fixed fields do not change block placement. Each target has
            // already been checked against the root's registered layout.
            direct_value(root, 0, w);
            if (w.overflow) return 0;
            const auto begin = reinterpret_cast<std::uintptr_t>(&root);
            auto patch = [&]<class Field>(const XAssign<Field>& assignment) {
                char* dst = payload + (reinterpret_cast<std::uintptr_t>(assignment.target) - begin);
                std::memcpy(dst, assignment.source, sizeof(Field));
                zero_padding_bytes<Field>(dst);
            };
            std::apply([&](const auto&... a) { (patch(a), ...); }, set.items);
        } else {
            compose_value(root, 0, w, set);
            if (w.overflow) return 0;
        }
        write_compact_wire_header<T>(out, XWIRE_PAYLOAD_BEGIN + w.cursor);
        return sizeof(XWireHeader) + w.cursor;
    }


    // The destination owns this many characters already or has reserved room
    // for them. One graph walk writes the compact wire and sets its length.
    template<class T, class... M>
    XOFFSET_DETAIL_INLINE std::size_t write_compact_at_limit(std::string& out, std::size_t limit,
            const T& root, std::uint32_t slack_div, const ComposeSet<M...>& set, std::size_t offset = 0) {
        auto emit = [&root, &set, slack_div](char* dst, std::size_t room) noexcept {
            return slack_div == 0 ? write_compact_wire<true>(dst, room, root, 0, set)
                                  : write_compact_wire<false>(dst, room, root, slack_div, set);
        };
#if defined(__cpp_lib_string_resize_and_overwrite) && __cpp_lib_string_resize_and_overwrite >= 202110L
        // Repeated small packets often have the same length. When the wire fits
        // in the live string, it can be written without resizing to capacity.
        // Bound the first attempt so larger changing snapshots still take one walk.
        constexpr std::size_t small_packet = 512;
        const auto previous = out.size() - offset;
        if (previous >= compact_root_end<T>() && previous <= small_packet && previous < limit) {
            const auto actual = emit(out.data() + offset, previous);
            if (actual != 0) {
                if (actual != previous) out.resize(offset + actual);
                return actual;
            }
        }
        out.resize_and_overwrite(offset + limit, [&](char* dst, std::size_t) noexcept {
            return offset + emit(dst + offset, limit);
        });
#else
        out.resize(offset + limit);
        out.resize(offset + emit(out.data() + offset, limit));
#endif
        return out.size() - offset;
    }

    template<class T, class... M>
    XOFFSET_DETAIL_INLINE std::size_t write_reserved_compact(std::string& out, const T& root,
            std::uint32_t slack_div, const ComposeSet<M...>& set, std::size_t offset = 0, [[maybe_unused]] std::size_t hint = 0) {
        auto limit = compact_wire_limit(out.capacity() - offset);
        if (limit < compact_root_end<T>()) return 0;
#if !defined(__cpp_lib_string_resize_and_overwrite) || __cpp_lib_string_resize_and_overwrite < 202110L
        // resize() initializes new characters. A reusable network buffer can
        // have megabytes of capacity left from its previous large message.
        // Try the existing characters first, then grow only to the measured wire.
        const auto initialized = compact_wire_limit(out.size() - offset);
        if (initialized < limit) {
            if (initialized == 0 && hint != 0) {
                const auto trial = (std::min)(hint, limit);
                const auto written = write_compact_at_limit(out, trial, root, slack_div, set, offset);
                if (written != 0 || trial == limit) return written;
            }
            if (initialized >= compact_root_end<T>()) {
                // For similarly sized snapshots a little writable headroom can
                // avoid restarting a nested graph just because the next player
                // is larger. An output more than four times the previous length
                // may be left over from another workload. Leave its tail alone.
                constexpr std::size_t max_headroom = 4096;
                const auto extra = limit / 4 <= initialized
                    ? (std::min)(limit - initialized, max_headroom) : 0;
                const auto written = write_compact_at_limit(out, initialized + extra, root, slack_div, set, offset);
                if (written != 0) return written;
            }
            if constexpr (sizeof...(M) == 0) limit = measure_compact(root, limit, slack_div);
            else limit = measure_composed(root, limit, slack_div, set);
            if (limit == 0) return 0;
        }
#endif
        return write_compact_at_limit(out, limit, root, slack_div, set, offset);
    }

    // The caller has checked aliasing and sticky errors. Only write after the
    // format and size are known to fit, so a miss leaves the prior output intact.
    template<class T>
    bool VerifiedPathsAccess::write_reserved_checkpoint(XBufferCore& source, std::string& out,
                                                         XWireEmission emission) {
        if (out.capacity() < compact_root_end<T>() || !source.template root_is<T>()) return false;
        XBufferCore::DeferredImage image;
        if (!source.prepare_deferred_image(image)) return false;
        if (emission == XWireEmission::automatic) {
            if constexpr (compact_direct_supported<T>()) {
                bool compact = wire_prefers_compact(image.used, image.free_bytes);
                // A watched head can itself be in a retired block. The ordinary
                // snapshot resolves that watch after it has settled the block.
                if (!compact && source.spare_watched()) return false;
                compact = compact || root_spare_compact<T>(source, image.used, image.free_bytes);
                if (compact) {
                    constexpr auto slack = XCompactOptions{}.slack_div;
                    const T& root = *image_root<T>(source);
                    const auto size = measure_compact(root, compact_wire_limit(out.capacity()), slack);
                    if (size == 0) return false;
                    return write_compact_at_limit(out, size, root, slack, ComposeSet<>{}) != 0;
                }
            }
            emission = XWireEmission::free_runs;
        }
        if (image.used > out.capacity() ||
            (emission == XWireEmission::free_runs && image.free_bytes >= wire_free_run_min_gap) ||
            (emission == XWireEmission::zero_runs && image.used >= wire_zero_scan_min_payload)) return false;
#if defined(__cpp_lib_string_resize_and_overwrite) && __cpp_lib_string_resize_and_overwrite >= 202110L
        out.resize_and_overwrite(image.used, [&](char* dst, std::size_t) noexcept {
            source.write_deferred_image(dst, image);
            return image.used;
        });
#else
        out.resize(image.used);
        source.write_deferred_image(out.data(), image);
#endif
        return true;
    }


    template <class Root, std::size_t Member, std::size_t... I>
    consteval bool flat_projection_members(std::index_sequence<I...>) {
        return ((!compact_has_heads<typename schema::member_t<Root, I>::type>() || I == Member) && ...);
    }

    template <class Root, class Prefix, std::size_t... I>
    consteval bool flat_prefix_matches(std::index_sequence<I...>) {
        return ((std::is_same_v<schema::member_type_t<Root, I>, schema::member_type_t<Prefix, I>> &&
                 schema::member_t<Root, I>::offset == schema::member_t<Prefix, I>::offset) && ...);
    }

    // Owns the output so a stable-layout wire can retain its framing across
    // messages. The record and generated values are copied into its payload.
    enum class FlatRecordFraming { retained, sized_slots = 2 };

    template <class Root, std::size_t Member, class Element, FlatRecordFraming Framing = FlatRecordFraming::retained>
    class FlatRecordWriter {
        using Field = schema::member_t<Root, Member>;
        static_assert(is_wire_admitted_v<Root> && compact_direct_supported<Root>());
        static_assert(std::is_same_v<typename Field::type, XVector<Element>>);
        static_assert(std::is_trivially_copyable_v<Element> && !compact_has_heads<Element>());
        static_assert(flat_projection_members<Root, Member>(
            std::make_index_sequence<schema::member_count_v<Root>>{}));
#ifdef XOFFSET_REJECT_IMPLICIT_PADDING
        static_assert(!has_implicit_padding_v<Root>);
#endif
        static constexpr auto root_bytes = compact_root_end<Root>() - XWIRE_PAYLOAD_BEGIN;
        static constexpr auto max_bytes = (XBufferCore::MAX_PAYLOAD - compact_root_end<Root>()) & ~std::size_t(7u);
        static constexpr auto after_field = Field::offset + sizeof(typename Field::type);
        static constexpr std::align_val_t wire_alignment{64};
        struct Delete {
            void operator()(char* wire) const noexcept { ::operator delete(wire, wire_alignment); }
        };
        std::unique_ptr<char, Delete> wire_;
        std::size_t wire_size_ = 0;
        std::uint32_t capacity_ = 0;
        std::uint32_t size_ = 0;
        struct NoSlots {};
        // A slot keeps the V2 header and vector head for one troop count.
        // Larger records reuse a dynamically sized compact buffer.
        struct Slots {
            std::array<std::unique_ptr<char, Delete>, 5> wires;
            const char* current = nullptr;
        };
        XOFFSET_DETAIL_NO_UNIQUE_ADDRESS std::conditional_t<Framing == FlatRecordFraming::sized_slots, Slots, NoSlots> slots_;

        static constexpr std::size_t payload_extent(std::size_t count) noexcept {
            return (count * sizeof(Element) + 7u) & ~std::size_t(7u);
        }
        static constexpr std::size_t wire_bytes(std::size_t count) noexcept {
            return sizeof(XWireHeader) + root_bytes + payload_extent(count);
        }
        static constexpr auto nonempty_delta = static_cast<std::int32_t>(root_bytes - Field::offset);

        static std::span<const std::byte> sized_wire(const char* data) noexcept {
            if (!data) return {};
            std::uint32_t used;
            std::memcpy(&used, data + offsetof(XWireHeader, used_bytes), sizeof(used));
            return {reinterpret_cast<const std::byte*>(data), sizeof(XWireHeader) + used - XWIRE_PAYLOAD_BEGIN};
        }

        XOFFSET_DETAIL_NOINLINE static char* open_slot(
                std::unique_ptr<char, Delete>& slot, std::size_t count) {
            const auto used = XWIRE_PAYLOAD_BEGIN + root_bytes + payload_extent(count);
            std::unique_ptr<char, Delete> data(static_cast<char*>(::operator new(wire_bytes(count), wire_alignment)));
            std::memset(data.get(), 0, wire_bytes(count));
            const auto head = compact_wire_header<Root>(used);
            std::memcpy(data.get(), &head, sizeof(head));
            const auto size = static_cast<std::uint32_t>(count);
            write_container_head(data.get() + sizeof(XWireHeader), Field::offset,
                                 size == 0 ? 0 : nonempty_delta, size, size);
            slot = std::move(data);
            return slot.get();
        }

        XOFFSET_DETAIL_NOINLINE void resize_wire(std::size_t count) {
            if (count > max_bytes / sizeof(Element))
                XOFFSET_THROW(XException(XErrc::capacity_exceeded, "flat projection exceeds the wire limit"));
            const auto extent = (count * sizeof(Element) + 7u) & ~std::size_t(7u);
            const auto bytes = sizeof(XWireHeader) + root_bytes + extent;
            std::unique_ptr<char, Delete> next(static_cast<char*>(::operator new(bytes, wire_alignment)));
            std::memset(next.get(), 0, bytes);
            const auto head = compact_wire_header<Root>(XWIRE_PAYLOAD_BEGIN + root_bytes + extent);
            std::memcpy(next.get(), &head, sizeof(head));
            wire_ = std::move(next);
            if constexpr (Framing == FlatRecordFraming::retained) {
                wire_size_ = bytes;
                capacity_ = static_cast<std::uint32_t>(count);
            } else {
                // Adding one reserves zero for the unallocated state.
                capacity_ = static_cast<std::uint32_t>(count + 1);
            }
        }

    public:
        FlatRecordWriter() = default;
        FlatRecordWriter(const FlatRecordWriter&) = delete;
        FlatRecordWriter& operator=(const FlatRecordWriter&) = delete;

        std::span<const std::byte> wire() const noexcept {
            if constexpr (Framing == FlatRecordFraming::sized_slots)
                return sized_wire(slots_.current);
            else
                return {reinterpret_cast<const std::byte*>(wire_.get()), wire_size_};
        }

        template <class Prefix = Root, class Prepare, class Generate>
            requires std::is_invocable_r_v<std::size_t, Prepare&, Prefix&> &&
                     std::is_nothrow_invocable_r_v<Element, Generate&, std::size_t>
        XOFFSET_DETAIL_INLINE std::size_t write(Prepare prepare, Generate generate) {
            // A plain prefix can prepare the scalar fields without constructing
            // the vector whose head is emitted separately below.
            if constexpr (!std::is_same_v<Prefix, Root>) {
                static_assert(std::is_standard_layout_v<Prefix> && std::is_trivially_copyable_v<Prefix>);
                static_assert(Member + 1 == schema::member_count_v<Root> && after_field == sizeof(Root));
                static_assert(schema::member_count_v<Prefix> == Member && sizeof(Prefix) >= Field::offset);
                static_assert(flat_prefix_matches<Root, Prefix>(std::make_index_sequence<Member>{}));
            }
            Prefix root{};
            const auto count = std::size_t(prepare(root));
            char* output;
            if constexpr (Framing == FlatRecordFraming::retained) {
                if (count > capacity_ || !wire_) [[unlikely]] resize_wire(count);
                output = wire_.get();
            } else {
                if (count < slots_.wires.size()) [[likely]] {
                    auto& slot = slots_.wires[count];
                    output = slot ? slot.get() : open_slot(slot, count);
                } else {
                    if (count >= capacity_) [[unlikely]] resize_wire(count);
                    output = wire_.get();
                }
            }
            char* body = output + sizeof(XWireHeader);
            if constexpr (!std::is_same_v<Prefix, Root>) {
                [&]<std::size_t... I>(std::index_sequence<I...>) XOFFSET_DETAIL_LAMBDA_INLINE {
                    ((std::memcpy(body + schema::member_t<Prefix, I>::offset,
                                  &schema::member_t<Prefix, I>::get(root),
                                  sizeof(typename schema::member_t<Prefix, I>::type))), ...);
                }(std::make_index_sequence<schema::member_count_v<Prefix>>{});
            } else {
                const auto* source = reinterpret_cast<const char*>(&root);
                std::memcpy(body, source, Field::offset);
                if constexpr (after_field < sizeof(Root))
                    std::memcpy(body + after_field, source + after_field, sizeof(Root) - after_field);
            }
            zero_padding_bytes<Root>(body);
            if constexpr (root_bytes != sizeof(Root))
                std::memset(body + sizeof(Root), 0, root_bytes - sizeof(Root));
            const auto size = static_cast<std::uint32_t>(count);
            if constexpr (Framing == FlatRecordFraming::retained) {
                const auto delta = capacity_ == 0 ? 0 : nonempty_delta;
                write_container_head(body, Field::offset, delta, size, capacity_);
            } else if (count >= slots_.wires.size()) {
                write_container_head(body, Field::offset, nonempty_delta, size, size);
            }
            char* data = body + root_bytes;
            for (std::size_t i = 0; i < count; ++i) {
                char* slot_dst = data + i * sizeof(Element);
                ::new (static_cast<void*>(slot_dst)) Element(generate(i));
                zero_padding_bytes<Element>(slot_dst);
            }
            if constexpr (Framing == FlatRecordFraming::retained) {
                if (size_ > size) {
                    char* unused = data + count * sizeof(Element);
                    const auto removed = size_ - size;
                    if (removed == 1) std::memset(unused, 0, sizeof(Element));
                    else if (removed == 2) std::memset(unused, 0, 2 * sizeof(Element));
                    else std::memset(unused, 0, removed * sizeof(Element));
                }
                size_ = size;
                return wire_size_;
            } else {
                if constexpr (sizeof(Element) % 8 != 0)
                    std::memset(data + count * sizeof(Element), 0, payload_extent(count) - count * sizeof(Element));
                const auto used = static_cast<std::uint32_t>(XWIRE_PAYLOAD_BEGIN + root_bytes + payload_extent(count));
                if (count >= slots_.wires.size())
                    std::memcpy(output + offsetof(XWireHeader, used_bytes), &used, sizeof(used));
                slots_.current = output;
                return wire_bytes(count);
            }
        }
    };

    // Compact output first uses the caller's existing storage. A tight wire
    // may fit even when the source arena is much larger. The general path
    // handles an output allocation and re-resolves the source afterwards.
    // The output must not alias the source's storage (or hold it).
    XOFFSET_DETAIL_INLINE vstatus compact_check_alias_v(const std::string& out, const XBufferCore& candidate) {
        if (out.capacity() == (std::numeric_limits<std::size_t>::max)())
            XOFFSET_VFAIL_STD(std::length_error, XErrc::length_error,
                              "save_compact_into: output capacity overflows alias range");
        if (verified_paths_intersect(&out, sizeof(out), candidate.get_address(), candidate.get_size()) ||
            verified_paths_intersect(out.data(), out.capacity() + 1, candidate.get_address(), candidate.get_size()))
            XOFFSET_VFAIL(XException, XErrc::invalid_state, "save_compact_into: output aliases source storage");
        return vok();
    }

    XOFFSET_DETAIL_INLINE void compact_check_alias(const std::string& out, const XBufferCore& candidate) {
        XOFFSET_VREQUIRE(compact_check_alias_v(out, candidate));
    }

    template<class T>
    XOFFSET_DETAIL_INLINE bool VerifiedPathsAccess::try_save_compact_into(XBufferCore& source, std::string& out,
                                                                          std::uint32_t slack_div) {
        static_assert(compact_direct_supported<T>(),
            "save_compact<T>(): every stored type must be at most 8-byte aligned");
        static_assert(sizeof(XWireHeader) == XWIRE_PAYLOAD_BEGIN);
        if (!source.template root_is<T>()) return false;
        const auto* image = static_cast<const char*>(source.get_address());
        const auto* arena = std::launder(reinterpret_cast<const XBufferCore::arena_header*>(image));
        const std::size_t room = out.capacity();
        if constexpr (detail::save_self_check) {
#if XOFFSET_NO_EXCEPTIONS
            if (arena->magic != XBufferCore::image_magic || arena->used_end < XBufferCore::root_at ||
                arena->used_end > source.get_size())
                return false;
            if (out.capacity() == (std::numeric_limits<std::size_t>::max)() ||
                verified_paths_intersect(&out, sizeof(out), source.get_address(), source.get_size()) ||
                verified_paths_intersect(out.data(), out.capacity() + 1, source.get_address(), source.get_size()))
                return false;
#else
            if (arena->magic != XBufferCore::image_magic || arena->used_end < XBufferCore::root_at ||
                arena->used_end > source.get_size())
                XOFFSET_THROW(XException(XErrc::invalid_payload_header, "verified paths: payload header mismatch"));
            compact_check_alias(out, source);
#endif
        }
        const T& root = *image_root<T>(source);
        if (slack_div == 0 && arena->used_end > room) {
            // A mostly empty inventory can occupy a much larger arena than its wire.
            const auto size = measure_compact(root, compact_wire_limit(room), 0);
            return size != 0 && write_compact_at_limit(out, size, root, 0, ComposeSet<>{}) != 0;
        }
        return write_reserved_compact(out, root, slack_div, ComposeSet<>{}) != 0;
    }

    template<class T>
    XOFFSET_DETAIL_NOINLINE vstatus VerifiedPathsAccess::save_compact_into_v(XBufferCore& source, std::string& out,
                                                                             XCompactOptions options) {
        static_assert(compact_direct_supported<T>(),
            "save_compact<T>(): every stored type must be at most 8-byte aligned");
        const auto token = identity(source);
        XBufferCore* current = nullptr;
        XOFFSET_VTRY(owner_v(token, current));
        auto check_alias = [&](XBufferCore& candidate) -> vstatus { return compact_check_alias_v(out, candidate); };
        XOFFSET_VTRY(check_alias(*current));
        // A compact wire walks only live blocks and writes its own directory-free header.
        XWireHeader h{};
        XOFFSET_VTRY(header_v<T, false>(*current, h));
        XOFFSET_VTRY(owner_v(token, current));
        XOFFSET_VTRY(check_alias(*current));
        const ComposeSet<> none{};
        auto write = [&](XBufferCore& core) {
            return write_reserved_compact(out, *find_root<T>(core), options.slack_div, none);
        };
        if (options.slack_div != 0 || h.used_bytes <= out.capacity()) {
            if (write(*current) != 0) return vok();
        }
        const T& root = *find_root<T>(*current);
        const auto size = measure_compact(root, XBufferCore::MAX_PAYLOAD, options.slack_div);
        if (size == 0)
            XOFFSET_VFAIL(XException, XErrc::capacity_exceeded, "save_compact_into: compact payload exceeds the wire limit");
        if (size > out.max_size())
            XOFFSET_VFAIL_STD(std::length_error, XErrc::length_error,
                              "save_compact_into: output size exceeds string limit");
        if (size > out.capacity()) {
            // Only output-allocation/callback boundary. With slack the next
            // save tries the existing capacity first: leave headroom.
            out.reserve(options.slack_div == 0 ? size : size + (std::min)(size / 8, out.max_size() - size));
            XOFFSET_VTRY(owner_v(token, current));
            XOFFSET_VTRY(check_alias(*current));
            const auto used = std::size_t(h.used_bytes);
            XOFFSET_VTRY(header_v<T, false>(*current, h));
            if (std::size_t(h.used_bytes) != used)
                XOFFSET_VFAIL(XException, XErrc::invalid_state,
                              "save_compact_into: source changed beyond prepared output capacity");
        }
        if (write(*current) == 0)
            XOFFSET_VFAIL(XException, XErrc::capacity_exceeded,
                          "save_compact_into: source graph exceeds its payload");
        return vok();
    }

    template<class T>
    XOFFSET_DETAIL_NOINLINE void VerifiedPathsAccess::save_compact_into(XBufferCore& source, std::string& out,
                                                                        XCompactOptions options) {
        XOFFSET_VREQUIRE(save_compact_into_v<T>(source, out, options));
    }

    template<class T, class... M>
    XOFFSET_DETAIL_INLINE vstatus check_compact_targets_v(const T& root, const XAssign<M>&... assigns) {
        const auto begin = reinterpret_cast<std::uintptr_t>(&root);
        const std::pair<const char*, std::size_t> ranges[] = {
            {reinterpret_cast<const char*>(assigns.target), sizeof(M)}...};
        for (std::size_t i = 0; i < sizeof...(M); ++i) {
            const auto [p, n] = ranges[i];
            const auto offset = reinterpret_cast<std::uintptr_t>(p) - begin;
            if (offset > sizeof(T) || n > sizeof(T) - offset)
                XOFFSET_VFAIL(XException, XErrc::invalid_argument, "save_compact_into: assignment target is not inside the root");
            for (std::size_t j = 0; j < i; ++j)
                if (verified_paths_intersect(p, n, ranges[j].first, ranges[j].second))
                    XOFFSET_VFAIL(XException, XErrc::invalid_argument, "save_compact_into: assignment targets overlap");
        }
        if (!(compact_member_at_offset<T, M>(reinterpret_cast<std::uintptr_t>(assigns.target) - begin) && ...))
            XOFFSET_VFAIL(XException, XErrc::invalid_argument,
                          "save_compact_into: assignment target is not a member subobject of the root "
                          "(an element of a container cannot be a target)");
        return vok();
    }

    template<class... M>
    XOFFSET_DETAIL_INLINE vstatus check_compact_string_inputs_v(const XBuffer& source, const std::string& out,
            bool& too_large, const XAssign<M>&... assigns) {
        if (out.capacity() == (std::numeric_limits<std::size_t>::max)())
            XOFFSET_VFAIL_STD(std::length_error, XErrc::length_error, "compact save: invalid output capacity");
        const CompactStringStorage storage{CompactPacketRange::from(&out, sizeof(out)),
            CompactPacketRange::from(out.data(), out.capacity() + 1)};
        if (storage.overlaps(&source, sizeof(source)) || storage.overlaps(source.get_address(), source.get_size()))
            XOFFSET_VFAIL(XException, XErrc::invalid_state, "compact save: output aliases the draft");
        if constexpr (sizeof...(M) != 0) {
            const bool outside = (compact_has_heads<M>() || ...) &&
                storage.object.outside_arenas() && storage.characters.outside_arenas();
            const auto aliases = [&]<class U>(const XAssign<U>& a) {
                if (storage.overlaps(&a, sizeof(a))) return true;
                if constexpr (compact_has_heads<U>()) {
                    // An arena owns whole registered granules. A live value there,
                    // including a wire view backed by that arena, reads registered
                    // bytes. A nearby view in ordinary storage takes the exact walk.
                    if (outside && OwnerMap::reachable(a.source, sizeof(U)) &&
                        OwnerMap::entry(reinterpret_cast<std::uintptr_t>(a.source)) != 0) return false;
                    if (storage.overlaps(a.source, sizeof(U))) return true;
                    if (!a.source || (!storage.object.may_share_image(a) && !storage.characters.may_share_image(a))) return false;
                    CompactStringInputMeasure scan{{0, XBufferCore::MAX_PAYLOAD, 0}, storage};
                    compact_value(*a.source, scan);
                    too_large |= scan.overflow;
                    return scan.aliases;
                } else {
                    return storage.overlaps(a.source, sizeof(U));
                }
            };
            if ((aliases(assigns) || ...))
                XOFFSET_VFAIL(XException, XErrc::invalid_state, "compact save: output aliases an assignment");
        }

        return vok();
    }

    // Only a capacity miss takes a snapshot. Growing out may invoke a host
    // allocation callback that moves a donor. Read the complete wire first.
    template<class T, class... M>
    XOFFSET_DETAIL_NOINLINE vstatus grow_compact_string_v(std::string& out, std::size_t offset,
            const T& root, std::uint32_t slack, const ComposeSet<M...>& set, std::size_t hint) {
        // A small frame can be captured in one walk, even on its first send.
        char stack_wire[2048];
        std::unique_ptr<char, decltype(&std::free)> heap(nullptr, &std::free);
        auto room = sizeof(stack_wire);
        if (hint > room) {
            heap.reset(static_cast<char*>(std::malloc(hint)));
            if (heap) room = hint;
        }
        auto capture = [&](char* dst, std::size_t limit) noexcept {
            return slack == 0 ? write_compact_wire<true>(dst, limit, root, 0, set)
                              : write_compact_wire<false>(dst, limit, root, slack, set);
        };
        char* data = heap ? heap.get() : stack_wire;
        const auto captured = capture(data, room);
        const auto size = captured ? captured : measure_composed(root, XBufferCore::MAX_PAYLOAD, slack, set);
        if (size == 0)
            XOFFSET_VFAIL(XException, XErrc::capacity_exceeded, "compact save: payload exceeds the wire limit");
        if (size > out.max_size() - offset)
            XOFFSET_VFAIL_STD(std::length_error, XErrc::length_error, "compact save: frame exceeds the string limit");
        if (!captured) {
            heap.reset();
            heap.reset(static_cast<char*>(std::malloc(size)));
            if (!heap) XOFFSET_VFAIL_BAD_ALLOC();
            data = heap.get();
            if (capture(data, size) != size)
                XOFFSET_VFAIL(XException, XErrc::invalid_state, "compact save: source changed during capture");
        }
        const auto total = offset + size;
        out.resize(offset);
        out.reserve(total + (std::min)(size / 8, out.max_size() - total));
        out.append(data, size);
        return vok();
    }

}

    template<class T, class... M>
    detail::vstatus XBuffer::save_compact_string_v(std::string& out, std::size_t offset,
                                                XCompactOptions options, const XAssign<M>&... assigns) {
        static_assert(detail::member_types_explained_v<T> && is_wire_admitted_v<T> && detail::compact_direct_supported<T>(),
                      "compact save: T must be an admitted wire type with at most 8-byte alignment");
#ifdef XOFFSET_REJECT_IMPLICIT_PADDING
        static_assert(!has_implicit_padding_v<T>, "compact save: implicit padding is disabled");
#endif
        if (offset > out.size())
            XOFFSET_VFAIL(XException, XErrc::invalid_argument, "compact save: offset past the end of the string");
        bool too_large = false;
        XOFFSET_VTRY(detail::check_compact_string_inputs_v(*this, out, too_large, assigns...));
        XOFFSET_ROLLBACK_BEGIN
            if (emit_failed()) XOFFSET_VTRY(recorded_emit_error_v());
            if (!root_is<T>()) XOFFSET_VTRY(require_compact_root_v<T>());
            const auto* image = arena();
            if (!image || image->magic != XBufferCore::image_magic || image->used_end < detail::compact_root_end<T>() ||
                image->used_end > get_size() || image->used_end > MAX_PAYLOAD)
                XOFFSET_VFAIL(XException, XErrc::invalid_payload_header, "compact save: invalid source image extent");
            const T& root = *detail::image_root<T>(*this);
            if constexpr (sizeof...(M) != 0) {
                if ((!assigns.source || ...))
                    XOFFSET_VFAIL(XException, XErrc::invalid_argument, "compact save: missing assignment source");
                XOFFSET_VTRY(detail::check_compact_targets_v(root, assigns...));
            }
            if (too_large)
                XOFFSET_VFAIL(XException, XErrc::capacity_exceeded, "compact save: source exceeds the wire limit");
            const detail::ComposeSet<M...> set{std::tuple<const XAssign<M>&...>(assigns...)};
            // A retained wire already supplies a writable size. C++23 can
            // write directly up to capacity even when the caller cleared the string.
#if defined(__cpp_lib_string_resize_and_overwrite) && __cpp_lib_string_resize_and_overwrite >= 202110L
            constexpr bool try_without_hint = true;
#else
            // Fixed replacements leave all block sizes as in the draft.
            constexpr bool fixed_fields = sizeof...(M) != 0 && (!detail::compact_has_heads<M>() && ...);
            const bool try_without_hint = (fixed_fields && offset == 0) ||
                                          out.size() - offset >= detail::compact_root_end<T>();
#endif
            if (try_without_hint && detail::write_reserved_compact(out, root, options.slack_div, set, offset)) {
                return detail::vok();
            }
            // Estimate empty suffixes and cold snapshots from recent writes.
            // Keep the estimate for varying messages, but drop it immediately
            // when a large snapshot is followed by a much smaller one.
#if XOFFSET_THREAD_CACHES
            static thread_local std::uint32_t hint = 0;
#else
            constexpr std::size_t hint = 0;
#endif
            if (try_without_hint || !detail::write_reserved_compact(out, root, options.slack_div, set, offset, hint)) {
                XOFFSET_VTRY(detail::grow_compact_string_v(out, offset, root, options.slack_div, set, hint));
            }
#if XOFFSET_THREAD_CACHES
            const auto size = out.size() - offset;
            if (size <= 64 * 1024) {
                const auto next = std::uint32_t(size + (std::min)(std::size_t(8192), size / 4 + 64));
                hint = hint > 6 * next ? next : (std::max)(next, hint - hint / 96);
            } else {
                hint = 0;
            }
#endif
        XOFFSET_ROLLBACK_END(out.resize(offset))
        return detail::vok();
    }

    template<class T, class... M>
    detail::vstatus XBuffer::save_compact_span_v(std::span<char> out, XCompactOptions options,
                                                std::size_t& size, const XAssign<M>&... assigns) {
        static_assert(detail::compact_direct_supported<T>(),
                      "save_compact<T>(): every stored type must be at most 8-byte aligned");
        if (emit_failed()) [[unlikely]] return recorded_emit_error_v();
        if (detail::verified_paths_intersect(out.data(), out.size(), get_address(), get_size()) ||
            detail::verified_paths_intersect(out.data(), out.size(), this, sizeof(*this)))
            XOFFSET_VFAIL(XException, XErrc::invalid_state, "save_compact_into: output aliases source storage");

        static_assert(detail::member_types_explained_v<T> && is_wire_admitted_v<T>,
                      "save_compact_into<T>(): T must be an admitted wire type");
#ifdef XOFFSET_REJECT_IMPLICIT_PADDING
        static_assert(!has_implicit_padding_v<T>, "save_compact_into<T>(): implicit padding is disabled");
#endif
        static_assert(sizeof(XWireHeader) == XWIRE_PAYLOAD_BEGIN);
        if (!root_is<T>()) [[unlikely]] {
            XOFFSET_VTRY(require_compact_root_v<T>());
        }
        const auto* image = arena();
        if (!image || image->magic != XBufferCore::image_magic || image->used_end < detail::compact_root_end<T>() ||
            image->used_end > get_size() || image->used_end > MAX_PAYLOAD) [[unlikely]]
            XOFFSET_VFAIL(XException, XErrc::invalid_payload_header, "save_compact_into: invalid source image extent");
        const T& root = *detail::image_root<T>(*this);
        const auto limit = detail::compact_wire_limit(out.size());
        const auto slack = options.slack_div;
        const detail::ComposeSet<M...> set{std::tuple<const XAssign<M>&...>(assigns...)};
        if constexpr (sizeof...(M) != 0) {
            XOFFSET_VTRY(detail::check_compact_targets_v(root, assigns...));
            const auto overlaps = [&](const void* p, std::size_t bytes) {
                return detail::verified_paths_intersect(out.data(), out.size(), p, bytes);
            };
            if (((overlaps(assigns.source, sizeof(M)) || overlaps(&assigns, sizeof(assigns))) || ...))
                XOFFSET_VFAIL(XException, XErrc::invalid_state, "save_compact_into: output aliases an assignment source");
        }
        if constexpr ((detail::compact_has_heads<M>() || ...)) {
            const detail::CompactPacketRange packet{reinterpret_cast<std::uintptr_t>(out.data()),
                out.empty() ? 0 : reinterpret_cast<std::uintptr_t>(&out.back())};
            // The entire draft and all assignment heads have already been checked.
            // Nearby packet storage needs an exact check of each block the writer reads.
            const bool check_sources = !out.empty() && (packet.may_share_image(assigns) || ...);
            bool aliases = false;
            auto scan = [&]<bool Tight, bool CheckSources>() XOFFSET_DETAIL_LAMBDA_INLINE {
                detail::CompactSpanMeasure<Tight, CheckSources> w{{detail::compact_root_end<T>(), MAX_PAYLOAD, slack}, packet};
                detail::compose_value(root, XWIRE_PAYLOAD_BEGIN, w, set);
                aliases = w.aliases;
                return w.overflow ? std::size_t{} : w.cursor;
            };
            auto measure = [&]<bool Tight>() XOFFSET_DETAIL_LAMBDA_INLINE {
                return check_sources ? scan.template operator()<Tight, true>() : scan.template operator()<Tight, false>();
            };
            size = slack == 0 ? measure.template operator()<true>() : measure.template operator()<false>();
            if (aliases)
                XOFFSET_VFAIL(XException, XErrc::invalid_state, "save_compact_into: output aliases an assignment source");
            if (size == 0)
                XOFFSET_VFAIL(XException, XErrc::capacity_exceeded, "save_compact_into: composed payload exceeds the wire limit");
            if (size > out.size()) return detail::vok();
        } else {
            // Scalar assignments preserve the layout. Tight blocks fit in the
            // source's used bytes. Slack starts at eight elements. Each padded
            // vector block fits in twice its source block (three times for divisor 1).
            const unsigned factor = slack == 0 ? 1u : (slack == 1 ? 3u : 2u);
            if (std::uint64_t(image->used_end) * factor > limit) {
                size = detail::measure_compact(root, MAX_PAYLOAD, slack);
                if (size == 0)
                    XOFFSET_VFAIL(XException, XErrc::capacity_exceeded, "save_compact_into: compact payload exceeds the wire limit");
                if (size > out.size()) return detail::vok();
            }
        }
        size = slack == 0 ? detail::write_compact_wire<true>(out.data(), limit, root, 0, set)
                          : detail::write_compact_wire<false>(out.data(), limit, root, slack, set);
        if (size == 0)
            XOFFSET_VFAIL(XException, XErrc::capacity_exceeded, "save_compact_into: source graph exceeds its payload");
        return detail::vok();
    }

} // namespace XOffsetDatastructure
