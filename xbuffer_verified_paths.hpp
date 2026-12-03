#pragma once

// Included after the main definitions. Standalone inclusion is also supported.
#include "xbuffer.hpp"
#include <array>
#include <tuple>


namespace xbuffer {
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
    XBUFFER_DETAIL_INLINE bool root_spare_compact(XBufferCore& source, std::uint64_t used,
                                                  std::uint64_t free_bytes) noexcept;

    // Out of line: its hole vector and graph walk stay out of header's frame.
    template<class T>
    XBUFFER_DETAIL_NOINLINE vstatus VerifiedPathsAccess::rebuild_free_table_v(T& root, XBufferCore& source) {
        std::vector<XBufferCore::WireHole> holes;
        XBUFFER_VTRY(verify_structural_wire_graph(root, source, default_memory_resource(),
                                                  nullptr, 0, false, &holes));
        return source.replace_free_blocks_v(holes);
    }

    template<class T>
    XBUFFER_DETAIL_NOINLINE void VerifiedPathsAccess::rebuild_free_table(T& root, XBufferCore& source) {
        XBUFFER_VREQUIRE(rebuild_free_table_v<T>(root, source));
    }

    template<class T, bool ImageDirectory>
    vstatus VerifiedPathsAccess::header_v(XBufferCore& source, XWireHeader& out_header) {
        static_assert(member_types_explained_v<T> && is_wire_admitted_v<T>,
            "XBuffer: T cannot be sent or received: it is not an admitted wire type. The other errors "
            "of this build say why (a member type, a base class, the layout, or a missing field list).");
#ifdef XBUFFER_REJECT_IMPLICIT_PADDING
        static_assert(!has_implicit_padding_v<T>,
            "XBUFFER_REJECT_IMPLICIT_PADDING: the wire type has implicit padding (threat model T5/P3)");
#endif
        // A root key of T is what root<T>() reads: make<T>() or a verified
        // load of T admitted it, so typed access and the schema binding are
        // as the checks below find them and the root is at root_at. Any
        // other key runs those checks and the lookup.
        T* root = source.template root_is<T>() ? image_root<T>(source) : nullptr;
        if (!root) {
            if (!source.typed_root_access_allowed_)
                XBUFFER_VFAIL(XException, XErrc::no_root, "verified paths: typed source required");
            const auto* image = source.arena();
            if (source.root_named() && image &&
                (image->root_type_id != wire_root_type_id<T>() || image->schema_hash != wire_schema_hash<T>()))
                XBUFFER_VFAIL(XException, XErrc::schema_mismatch, "verified paths: schema mismatch");
        }
        const auto* arena = source.arena();
        if (!arena || arena->magic != XBufferCore::image_magic)
            XBUFFER_VFAIL(XException, XErrc::invalid_payload_header, "verified paths: payload header mismatch");
        if (arena->used_end < XBufferCore::min_payload_size() ||
            arena->used_end > source.get_size() || arena->used_end > XBufferCore::MAX_PAYLOAD)
            XBUFFER_VFAIL(XException, XErrc::invalid_payload_header, "verified paths: payload used_end out of range");
        if (!root) {
            root = find_root<T>(source);
            if (!root) XBUFFER_VFAIL(XException, XErrc::root_mismatch, "verified paths: root not found");
        }
        // The free state travels in the image: recompute it exactly if a
        // host allocation failure (or an unverified load) left it incomplete.
        // Not for a wire without the image's free state (compact_header_v).
        if constexpr (ImageDirectory)
            if (!source.free_table_complete()) [[unlikely]] XBUFFER_VTRY(rebuild_free_table_v<T>(*root, source));
        const auto* sm = source.arena();
        out_header = make_wire_header<T>(sm->used_end, sm->free_dir, sm->free_bytes);
        return vok();
    }

    template<class T>
    XWireHeader VerifiedPathsAccess::header(XBufferCore& source) {
        XWireHeader h{};
        XBUFFER_VREQUIRE(header_v<T>(source, h));
        return h;
    }

    // The output must not alias the source's storage (or hold it).
    XBUFFER_DETAIL_INLINE vstatus save_check_alias_v(const std::string& out, const XBufferCore& candidate) {
        if (out.capacity() == (std::numeric_limits<std::size_t>::max)())
            XBUFFER_VFAIL_STD(std::length_error, XErrc::length_error,
                              "save_verified_into: output capacity overflows alias range");
        if (verified_paths_intersect(&out, sizeof(out), candidate.get_address(), candidate.get_size()) ||
            verified_paths_intersect(out.data(), out.capacity() + 1, candidate.get_address(), candidate.get_size()))
            XBUFFER_VFAIL(XException, XErrc::invalid_state, "save_verified_into: output aliases source storage");
        return vok();
    }

    XBUFFER_DETAIL_INLINE void save_check_alias(const std::string& out, const XBufferCore& candidate) {
        XBUFFER_VREQUIRE(save_check_alias_v(out, candidate));
    }

    // A dense wire into a reused output (each message of a stream) is
    // written by save_small_into, inline in this function's small frame;
    // every other save takes save_into_general, whose locals (gap list,
    // reserve path) a message written here does not touch.
    template<class T>
    void VerifiedPathsAccess::save_into(XBufferCore& source, std::string& out, XSaveOptions options) {
        if (source.has_deferred_frees()) [[unlikely]] {
            XBUFFER_VREQUIRE(save_quarantined_into_v<T>(source, out, options));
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
                XBUFFER_VTRY(save_watched_into_v<T>(source, out, handled));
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
                    XBUFFER_VTRY(save_root_spare_into_v<T>(source, out, handled));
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
    XBUFFER_DETAIL_INLINE bool VerifiedPathsAccess::save_small_into(XBufferCore& source, std::string& out,
                                                                        XWireEmission emission) {
        static_assert(member_types_explained_v<T> && is_wire_admitted_v<T>,
            "XBuffer: T cannot be sent or received: it is not an admitted wire type. The other errors "
            "of this build say why (a member type, a base class, the layout, or a missing field list).");
#ifdef XBUFFER_REJECT_IMPLICIT_PADDING
        static_assert(!has_implicit_padding_v<T>,
            "XBUFFER_REJECT_IMPLICIT_PADDING: the wire type has implicit padding (threat model T5/P3)");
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
#if XBUFFER_NO_EXCEPTIONS
            if (arena->magic != XBufferCore::image_magic || used < XBufferCore::root_at || used > source.get_size())
                return false;
            if (out.capacity() == (std::numeric_limits<std::size_t>::max)() ||
                verified_paths_intersect(&out, sizeof(out), source.get_address(), source.get_size()) ||
                verified_paths_intersect(out.data(), out.capacity() + 1, source.get_address(), source.get_size()))
                return false;
#else
            if (arena->magic != XBufferCore::image_magic || used < XBufferCore::root_at || used > source.get_size())
                XBUFFER_THROW(XException(XErrc::invalid_payload_header, "verified paths: payload header mismatch"));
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
    XBUFFER_DETAIL_NOINLINE vstatus VerifiedPathsAccess::save_watched_into_v(XBufferCore& source, std::string& out,
                                                                             bool& handled) {
        if constexpr (compact_direct_supported<T>()) {
            if (!source.free_table_complete()) [[unlikely]] {
                XWireHeader unused{};
                XBUFFER_VTRY(header_v<T>(source, unused));
            }
            const auto* arena = source.arena();
            if (arena && (wire_prefers_compact(arena->used_end, arena->free_bytes) ||
                          wire_prefers_compact(arena->used_end, arena->free_bytes + source.watched_spare_bytes()) ||
                          root_spare_compact<T>(source, arena->used_end, arena->free_bytes))) {
                constexpr auto slack_div = XCompactOptions{}.slack_div;
                if (!try_save_compact_into<T>(source, out, slack_div))
                    XBUFFER_VTRY(save_compact_into_v<T>(source, out, XCompactOptions{}));
                handled = true;
                return vok();
            }
        }
        handled = save_small_into<T, true>(source, out, XWireEmission::automatic);
        return vok();
    }

    template<class T>
    XBUFFER_DETAIL_NOINLINE bool VerifiedPathsAccess::save_watched_into(XBufferCore& source, std::string& out) {
        bool handled = false;
        XBUFFER_VREQUIRE(save_watched_into_v<T>(source, out, handled));
        return handled;
    }

    // A scope of the source holds retired blocks (builds with pin
    // quarantine; a scoped checkpoint save): the wire of the image as the
    // scope will leave it (the held blocks retired in list order, as
    // release_quarantine does), the source unchanged. An image that goes as
    // it is (dense, or an emission that keeps it so, decided as save_verified
    // decides for the settled extent and free bytes) is written straight
    // into a reused output that holds it, when its free directory needs
    // neither to move nor to grow (write_reserved_checkpoint). Anything else
    // is saved from a copy of the buffer settled as the scope will leave it.
    template<class T>
    bool VerifiedPathsAccess::write_reserved_checkpoint(XBufferCore& source, std::string& out,
                                                        XWireEmission emission) {
        if (!source.template root_is<T>() || !source.send_flags_clear()) return false;
        XBufferCore::DeferredImage image;
        if (!source.prepare_deferred_image(image)) return false;
        const std::size_t used = image.used;
        if (used > out.capacity()) return false;
        if (emission != XWireEmission::dense) {
            if (used >= save_small_max) return false;
            if (emission == XWireEmission::zero_runs) {
                if (used >= wire_zero_scan_min_payload) return false;
            } else if (emission == XWireEmission::automatic || emission == XWireEmission::free_runs) {
                if (image.free_bytes >= wire_auto_compact_min_free) return false;
                if (emission == XWireEmission::automatic &&
                    root_spare_compact<T>(source, image.used, image.free_bytes)) return false;
            } else {
                return false;
            }
        }
#if defined(__cpp_lib_string_resize_and_overwrite) && __cpp_lib_string_resize_and_overwrite >= 202110L
        out.resize_and_overwrite(used, [&](char* destination, std::size_t) noexcept {
            source.write_deferred_image(destination, image);
            return used;
        });
#else
        out.resize(used);
        source.write_deferred_image(out.data(), image);
#endif
        return true;
    }

    template<class T>
    XBUFFER_DETAIL_NOINLINE vstatus VerifiedPathsAccess::save_quarantined_into_v(XBufferCore& source, std::string& out,
                                                                                 XSaveOptions options) {
        XBUFFER_VTRY(save_check_alias_v(out, source));
        if (write_reserved_checkpoint<T>(source, out, options.emission)) return vok();
        // The owner records (the source's here, the copy's below) are taken
        // only in builds where this function can run: default builds, where
        // it is never called, instantiate none of their code.
        Identity token;
        if constexpr (pin_quarantine) {
            XBUFFER_VTRY(identity_v(source, token));
        }
        const auto* sm = source.arena();
        if (!sm) XBUFFER_VFAIL(XException, XErrc::invalid_payload_header, "verified paths: payload header mismatch");
        const std::uint32_t used = sm->used_end, dir = sm->free_dir, free_bytes = sm->free_bytes;
        const std::size_t held = source.quarantine_.size();
        // The copy's storage is a host allocation: the source is resolved
        // again after it, and once more before the output is published.
        XUntypedBuffer image;
        XBufferCore& copy = image;
        XBUFFER_VTRY(copy.init_fresh_v(source.get_size(), source.clone_capacity()));
        XBufferCore* current = nullptr;
        XBUFFER_VTRY(owner_v(token, current));
        XBUFFER_VTRY(copy.checkpoint_state_from_v(*current));
        // The copy's own record, taken here: the save below finds it made.
        Identity copy_token;
        if constexpr (pin_quarantine) {
            XBUFFER_VTRY(identity_v(copy, copy_token));
        }
        auto check_source = [&]() -> vstatus {
            XBUFFER_VTRY(owner_v(token, current));
            XBUFFER_VTRY(save_check_alias_v(out, *current));
            const auto* h = current->arena();
            if (!h || !current->has_deferred_frees() || h->used_end != used || h->free_dir != dir ||
                h->free_bytes != free_bytes || current->quarantine_.size() != held)
                XBUFFER_VFAIL(XException, XErrc::invalid_state,
                              "save_verified_into: source changed during checkpoint");
            return vok();
        };
        if (options.emission == XWireEmission::dense) {
            XWireHeader h{};
            XBUFFER_VTRY(header_v<T>(copy, h));
            if (h.used_bytes > out.capacity()) out.reserve(h.used_bytes);
            XBUFFER_VTRY(check_source());
            return save_into_v<T>(copy, out, options);
        }
        // The other emissions may allocate (gap lists, compact sizing):
        // staged, then published once the source and output pass again.
        std::string staged;
        XBUFFER_VTRY(save_into_v<T>(copy, staged, options));
        XBUFFER_VTRY(check_source());
        if (staged.size() > out.capacity()) out.swap(staged);
        else out.assign(staged);
        return vok();
    }

    // Large explicit zero-run saves. The ordinary dense and automatic paths
    // do not sample the image or allocate a second string. `into` names the
    // caller's entry point in messages: save_verified_into (or its try_
    // forms) when true, the value-returning save_verified when false.
    template<class T>
    XBUFFER_DETAIL_NOINLINE vstatus VerifiedPathsAccess::save_zero_into_v(XBufferCore& source, std::string& out,
                                                                           bool into) {
        const auto token = identity(source);
        XBufferCore* current = nullptr;
        XWireHeader header{};
        // header_v can rebuild the free directory, a host allocation and so a
        // callback boundary: the owner is resolved again after it, and every
        // image pointer below is taken after the last header_v call.
        auto resolve = [&]() -> vstatus {
            XBUFFER_VTRY(owner_v(token, current));
            XBUFFER_VTRY(header_v<T>(*current, header));
            XBUFFER_VTRY(owner_v(token, current));
            return save_check_alias_v(out, *current);
        };
        XBUFFER_VTRY(resolve());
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
            XBUFFER_VTRY(resolve());
            if (header.used_bytes != initial.used_bytes || header.free_dir != initial.free_dir ||
                header.free_bytes != initial.free_bytes)
                XBUFFER_VFAIL(XException, XErrc::invalid_state,
                              into ? "save_verified_into: source changed while reserving output"
                                   : "save_verified<T>(): source changed while reserving output");
            return vok();
        };
        for (unsigned attempt = 0; ; ++attempt) {
            if (needed > staged.max_size())
                XBUFFER_VFAIL_STD(std::length_error, XErrc::length_error,
                                  into ? "save_verified_into: output size exceeds string limit"
                                       : "save_verified<T>(): output size exceeds string limit");
#if XBUFFER_NO_EXCEPTIONS
            staged.reserve(needed);
#else
            try {
                staged.reserve(needed);
            } catch (const std::bad_alloc&) {
                if (attempt != 0 || out.capacity() >= sizeof(header)) throw;
                XBUFFER_VTRY(recheck());
                // A sampled reservation can exceed an allocator's budget even
                // when the actual wire fits. Retry only for a smaller exact size.
                const auto exact = scan_wire_zero_runs(image(), used, [](std::size_t, const auto&) {});
                if (exact.bytes >= needed) throw;
                staged.reserve(exact.bytes);
            }
#endif
            XBUFFER_VTRY(recheck());
            needed = write_zero_wire_reserved(staged, header, image());
            if (needed <= staged.capacity()) break;
            // A second miss requires an intervening edit. The dense upper bound
            // guarantees that the next attempt fits for any values of this shape.
            if (attempt != 0) needed = used;
        }
        // The wire is complete: shrinking copies it and reads no source, so
        // the source is not examined again.
        if (staged.capacity() > 256 && staged.size() < staged.capacity() / 2u) staged.shrink_to_fit();
        out.swap(staged);
        return vok();
    }

    template<class T>
    XBUFFER_DETAIL_NOINLINE vstatus VerifiedPathsAccess::save_into_general_v(XBufferCore& source, std::string& out,
                                                                             XSaveOptions options) {
        // An empty buffer (moved from, or never given content) has no image
        // and no owner to resolve: refused as save_verified refuses it.
        if (!source.arena()) [[unlikely]]
            XBUFFER_VFAIL(XException, XErrc::no_root, "save_verified_into<T>(): no root object of requested type");
        if (options.emission == XWireEmission::zero_runs && source.arena()->used_end >= wire_zero_scan_min_payload)
            return save_zero_into_v<T>(source, out, true);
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
                    XBUFFER_VTRY(header_v<T>(source, unused));
                    if constexpr (root_spare_scanned<T>()) {
                        const auto* arena = source.arena();
                        if (arena && arena->used_end >= wire_spare_scan_min && source.template root_is<T>()) {
                            bool handled = false;
                            XBUFFER_VTRY(save_root_spare_into_v<T>(source, out, handled));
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
        auto check_alias = [&](XBufferCore& candidate) XBUFFER_DETAIL_LAMBDA_INLINE -> vstatus {
            return save_check_alias_v(out, candidate);
        };
        const auto emission = options.emission;
        // A shared record is an identity, not a mapping pin. Resolve it after
        // reserve/new_handler; a moved owner may even be a plain XBufferCore.
        const auto token = identity(source);
        XBufferCore* current = nullptr;
        XBUFFER_VTRY(owner_v(token, current));
        XBUFFER_VTRY(check_alias(*current));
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
            XBUFFER_VTRY(owner_v(token, current));
            XBUFFER_VTRY(check_alias(*current));
            XBUFFER_VTRY(header_v<T>(*current, final_header));
            if (final_header.used_bytes != before || final_header.free_dir != before_dir ||
                final_header.free_bytes != before_bytes)
                XBUFFER_VFAIL(XException, XErrc::invalid_state,
                              "save_verified_into: source changed while preparing the output");
            final_size = size_of(final_header, gaps);
        }
        if (final_size == 0 || final_size > out.capacity()) {
            XWireHeader initial{};
            XBUFFER_VTRY(header_v<T>(*current, initial));
            gaps = gaps_of(*current, initial.used_bytes);
            const auto prepared_size = size_of(initial, gaps);
            if (prepared_size > out.max_size())
                XBUFFER_VFAIL_STD(std::length_error, XErrc::length_error,
                                  "save_verified_into: output size exceeds string limit");
            out.reserve(prepared_size);
            XBUFFER_VTRY(owner_v(token, current));
            XBUFFER_VTRY(check_alias(*current));
            XBUFFER_VTRY(header_v<T>(*current, final_header));
            final_size = size_of(final_header, gaps);
            if (final_size > out.capacity() || final_size != prepared_size || !same_holes(initial, final_header))
                XBUFFER_VFAIL(XException, XErrc::invalid_state,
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
    XBUFFER_DETAIL_NOINLINE void VerifiedPathsAccess::save_into_general(XBufferCore& source, std::string& out,
                                                                        XSaveOptions options) {
        XBUFFER_VREQUIRE(save_into_general_v<T>(source, out, options));
    }
}

namespace detail {
    // ---- save_compact: canonical wire by direct traversal ----------------
    // Canonical layout: image header, root at offset 40, then every block in
    // validation (pre)order, each starting where the previous one ends:
    // capacity == size, strings of at most 10 bytes inline, empty containers
    // without storage, no holes (the tests' XCompactor oracle builds the same), written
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
    XBUFFER_DETAIL_INLINE void write_container_head(char* base, std::size_t at, std::int32_t data_delta,
                                                         std::uint32_t size, std::uint32_t capacity) noexcept {
        const std::uint64_t low = std::uint64_t(static_cast<std::uint32_t>(data_delta)) | (std::uint64_t(size) << 32);
        std::memcpy(base + at, &low, 8);
        std::memcpy(base + at + 8, &capacity, 4);
    }
    XBUFFER_DETAIL_INLINE void write_inline_string(char* base, std::size_t at, const char* text,
                                                        std::uint32_t n) noexcept {
        std::uint64_t low;
        std::uint32_t high;
        fixed_detail::inline_string_words(text, n, low, high);
        std::memcpy(base + at, &low, 8);
        std::memcpy(base + at + 8, &high, 4);
    }

    // Capacity given to a vector of n elements (strings stay tight).
    template <class E>
    XBUFFER_DETAIL_INLINE std::uint32_t compact_capacity(std::uint32_t n, std::uint32_t slack_div) noexcept {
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
        // Advances over a block of `bytes` (padded to 8).
        bool block(std::size_t bytes) noexcept {
            const auto padded = (bytes + 7u) & ~std::size_t(7u);
            if (overflow || padded > limit - cursor) { overflow = true; return false; }
            cursor += padded;
            return true;
        }
    };
    static_assert(offsetof(XString, data_delta) == 0 && offsetof(XString, size_) == 4 &&
                  offsetof(XString, capacity_) == 8 && sizeof(XString) == 12);
    static_assert(offsetof(XVectorCore<int>, data_delta) == 0 && offsetof(XVectorCore<int>, size_) == 4 &&
                  offsetof(XVectorCore<int>, capacity_) == 8 && sizeof(XVectorCore<int>) == 12);

    // Measures the subtree of the source value `src`.
    template <class U>
    void compact_value(const U& src, CompactMeasure& w) noexcept;

    inline void compact_string(const XString& src, CompactMeasure& w) noexcept {
        const auto n = src.size();
        if (n > XString::inline_max) w.block(std::size_t(n) + 1u);
    }

    template <class E>
    void compact_vector(const XVectorCore<E>& src, CompactMeasure& w) noexcept {
        const auto n = src.size_;
        if (n == 0) return;
        if (!w.block(std::size_t(compact_capacity<E>(n, w.slack_div)) * sizeof(E))) return;
        if constexpr (compact_has_heads<E>()) {
            const E* elements = src.data();
            for (std::uint32_t i = 0; i < n; ++i) compact_value(elements[i], w);
        }
    }

    template <class U, std::size_t N>
    void compact_member_at(const U& src, CompactMeasure& w) noexcept {
        using member = schema::member_t<U, N>;
        using M = typename member::type;
        if constexpr (compact_has_heads<M>())
            compact_value(member::get(src), w);
    }

    template <class U>
    void compact_value(const U& src, CompactMeasure& w) noexcept {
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
    XBUFFER_DETAIL_INLINE std::int64_t root_spare_value(const U& src) noexcept {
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
            return [&]<std::size_t... I>(std::index_sequence<I...>) XBUFFER_DETAIL_LAMBDA_INLINE {
                return (std::int64_t(0) + ... + root_spare_value(schema::member_t<C, I>::get(src)));
            }(std::make_index_sequence<schema::member_count_v<C>>{});
        }
    }

    // root_spare_compact's test, for a source whose root is T's: the dead
    // bytes are the free bytes, the root's own spare and `watched_outside`
    // (the watched heads outside the root object).
    template <class T>
    XBUFFER_DETAIL_INLINE bool root_spare_prefers_compact(XBufferCore& source, std::uint64_t used,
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
    XBUFFER_DETAIL_INLINE bool root_spare_compact(XBufferCore& source, std::uint64_t used,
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
    XBUFFER_DETAIL_INLINE bool auto_compact_choice(XBufferCore& source) noexcept {
        const auto* arena = source.arena();
        if (!arena) return false;
        const std::uint64_t used = arena->used_end, free_bytes = arena->free_bytes;
        return wire_prefers_compact(used, free_bytes) ||
               (source.spare_watched() && wire_prefers_compact(used, free_bytes + source.watched_spare_bytes())) ||
               root_spare_compact<T>(source, used, free_bytes);
    }
    template<class T>
    XBUFFER_DETAIL_NOINLINE bool VerifiedPathsAccess::auto_compact(XBufferCore& source) {
        return auto_compact_choice<T>(source);
    }

    // The automatic emission from wire_spare_scan_min used bytes of a T
    // root (root_spare_scanned) with a complete free state (save_into's
    // small path, without watched heads; save_into_general after
    // recomputing the free state): compact when auto_compact_choice says
    // so, else the image as free_runs sends it (the small path's copy when
    // it can). Always sends; true for save_small_into's return.
    template<class T>
    XBUFFER_DETAIL_NOINLINE vstatus VerifiedPathsAccess::save_root_spare_into_v(XBufferCore& source, std::string& out,
                                                                                bool& handled) {
        if (auto_compact_choice<T>(source)) {
            constexpr auto slack_div = XCompactOptions{}.slack_div;
            if (!try_save_compact_into<T>(source, out, slack_div))
                XBUFFER_VTRY(save_compact_into_v<T>(source, out, XCompactOptions{}));
        } else if (!save_small_into<T, true>(source, out, XWireEmission::free_runs)) {
            XBUFFER_VTRY(save_into_general_v<T>(source, out, XSaveOptions{XWireEmission::free_runs}));
        }
        handled = true;
        return vok();
    }

    template<class T>
    XBUFFER_DETAIL_NOINLINE bool VerifiedPathsAccess::save_root_spare_into(XBufferCore& source, std::string& out) {
        bool handled = false;
        XBUFFER_VREQUIRE(save_root_spare_into_v<T>(source, out, handled));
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
        XBUFFER_DETAIL_INLINE std::uint32_t capacity_for(std::uint32_t n) const noexcept {
            if constexpr (Plain) return n;
            else return compact_capacity<E>(n, slack_div);
        }
        // Reserves `padded` bytes (a multiple of 8); false on overflow.
        XBUFFER_DETAIL_INLINE bool take(std::size_t padded, std::size_t& at) noexcept {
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
    XBUFFER_DETAIL_INLINE void direct_copy_words(char* dst, const char* src, std::size_t n) noexcept {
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
    XBUFFER_DETAIL_INLINE void direct_zero_words(char* dst, std::size_t n) noexcept {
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
    XBUFFER_DETAIL_INLINE void direct_string(const XString& src, std::size_t at, DirectWriter<P>& w) noexcept {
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
    XBUFFER_DETAIL_INLINE void direct_vector(const XVectorCore<E>& src, std::size_t at, DirectWriter<P>& w) noexcept {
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
        direct_copy_words(dst, from, words);
        if constexpr (sizeof(E) % 8u != 0) {
            if (const auto keep = live & 7u) { // live bytes of the last word
                std::uint64_t last;
                std::memcpy(&last, from + words - 8u, 8);
                last &= ~std::uint64_t(0) >> (64u - 8u * keep);
                std::memcpy(dst + words - 8u, &last, 8);
            }
        }
        if constexpr (!P) direct_zero_words(dst + words, padded - words);
        write_container_head(w.base, at, static_cast<std::int32_t>(data - at), n, cap);
        if constexpr (compact_has_heads<E>()) {
            for (std::uint32_t i = 0; i < n; ++i) direct_value(elements[i], data + std::size_t(i) * sizeof(E), w);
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
    XBUFFER_DETAIL_INLINE void write_compact_wire_header(char* out, std::size_t used) noexcept {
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
        XBUFFER_DETAIL_INLINE const C* find(const C* at) const noexcept {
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
        XBUFFER_DETAIL_INLINE bool meets(const void* p, std::size_t n) const noexcept {
            return std::apply([&](const auto&... a) {
                return (verified_paths_intersect(p, n, a.target, sizeof(*a.target)) || ...);
            }, items);
        }
    };

    // Entry check: the number of targets the walk below will find.
    template <class U, class Set>
    std::size_t compose_count(const U& draft, const Set& set) noexcept;
    template <class U, std::size_t N, class Set>
    std::size_t compose_count_member_at(const U& draft, const Set& set) noexcept {
        using member = schema::member_t<U, N>;
        return compose_count(member::get(draft), set);
    }
    template <class U, class Set>
    std::size_t compose_count(const U& draft, const Set& set) noexcept {
        using C = std::remove_cv_t<U>;
        if constexpr (Set::template targets<C>())
            if (set.find(&draft)) return 1;
        std::size_t found = 0;
        if constexpr (Set::template descend<C>()) {
            if (set.meets(&draft, sizeof(C))) {
                if constexpr (std::is_array_v<C>) {
                    for (std::size_t i = 0; i < std::extent_v<C>; ++i) found += compose_count(draft[i], set);
                } else {
                    static_for<schema::member_count_v<C>>([&](auto index) {
                        found += compose_count_member_at<C, decltype(index)::value>(draft, set);
                    });
                }
            }
        }
        return found;
    }

    template <class C>
    XBUFFER_DETAIL_INLINE void zero_padding_bytes(char* at) noexcept {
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

    template <class T, class Set>
    std::size_t measure_composed(const T& root, std::size_t limit, std::uint32_t slack_div, const Set& set) noexcept {
        if (limit < compact_root_end<T>()) return 0;
        CompactMeasure w{compact_root_end<T>(), limit, slack_div};
        compose_value(root, sizeof(XBufferCore::arena_header), w, set);
        return w.overflow ? 0 : w.cursor;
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
    template <bool Plain, class T, class Set>
    std::size_t write_compact_wire(char* out, std::size_t limit, const T& root, std::uint32_t slack_div,
                                    const Set& set) noexcept {
        constexpr std::size_t root_bytes = compact_root_end<T>() - XWIRE_PAYLOAD_BEGIN;
        if (limit < compact_root_end<T>()) return 0;
        char* payload = out + sizeof(XWireHeader);
        DirectWriter<Plain> w{payload, root_bytes, limit - XWIRE_PAYLOAD_BEGIN, slack_div};
        std::memcpy(payload, static_cast<const void*>(&root), sizeof(T));
        if constexpr (root_bytes != sizeof(T)) std::memset(payload + sizeof(T), 0, root_bytes - sizeof(T));
        compose_value(root, 0, w, set);
        if (w.overflow) return 0;
        write_compact_wire_header<T>(out, XWIRE_PAYLOAD_BEGIN + w.cursor);
        return sizeof(XWireHeader) + w.cursor;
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
#ifdef XBUFFER_REJECT_IMPLICIT_PADDING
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
        XBUFFER_DETAIL_NO_UNIQUE_ADDRESS std::conditional_t<Framing == FlatRecordFraming::sized_slots, Slots, NoSlots> slots_;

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

        XBUFFER_DETAIL_NOINLINE static char* open_slot(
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

        XBUFFER_DETAIL_NOINLINE void resize_wire(std::size_t count) {
            if (count > max_bytes / sizeof(Element))
                XBUFFER_THROW(XException(XErrc::capacity_exceeded, "flat projection exceeds the wire limit"));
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
        XBUFFER_DETAIL_INLINE std::size_t write(Prepare prepare, Generate generate) {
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
                [&]<std::size_t... I>(std::index_sequence<I...>) XBUFFER_DETAIL_LAMBDA_INLINE {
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

    // save_compact_into's path for a reused output (each message of a
    // stream): a root key of T (so the checks of the general path hold, as
    // in save_small_into) and an output whose storage holds the wire. Plain:
    // the wire is never longer than the source's used bytes, so those bound
    // it; with slack the write stops at the output's capacity. One walk of
    // the source writes the wire into the output: no host allocation, no
    // owner identity. False for anything else (out is then rewritten by the
    // general path).
    // The output must not alias the source's storage (or hold it).
    XBUFFER_DETAIL_INLINE vstatus compact_check_alias_v(const std::string& out, const XBufferCore& candidate) {
        if (out.capacity() == (std::numeric_limits<std::size_t>::max)())
            XBUFFER_VFAIL_STD(std::length_error, XErrc::length_error,
                              "save_compact_into: output capacity overflows alias range");
        if (verified_paths_intersect(&out, sizeof(out), candidate.get_address(), candidate.get_size()) ||
            verified_paths_intersect(out.data(), out.capacity() + 1, candidate.get_address(), candidate.get_size()))
            XBUFFER_VFAIL(XException, XErrc::invalid_state, "save_compact_into: output aliases source storage");
        return vok();
    }

    XBUFFER_DETAIL_INLINE void compact_check_alias(const std::string& out, const XBufferCore& candidate) {
        XBUFFER_VREQUIRE(compact_check_alias_v(out, candidate));
    }

    template<class T>
    XBUFFER_DETAIL_INLINE bool VerifiedPathsAccess::try_save_compact_into(XBufferCore& source, std::string& out,
                                                                          std::uint32_t slack_div) {
        static_assert(compact_direct_supported<T>(),
            "save_compact<T>(): every stored type must be at most 8-byte aligned");
        static_assert(sizeof(XWireHeader) == XWIRE_PAYLOAD_BEGIN);
        if (!source.template root_is<T>()) return false;
        const auto* image = static_cast<const char*>(source.get_address());
        const auto* arena = std::launder(reinterpret_cast<const XBufferCore::arena_header*>(image));
        const std::size_t room = out.capacity();
        if (slack_div == 0 && arena->used_end > room) return false;
        if constexpr (detail::save_self_check) {
#if XBUFFER_NO_EXCEPTIONS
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
                XBUFFER_THROW(XException(XErrc::invalid_payload_header, "verified paths: payload header mismatch"));
            compact_check_alias(out, source);
#endif
        }
        const auto limit = compact_wire_limit(room);
        if (limit == 0) return false;
        const T& root = *image_root<T>(source);
        const ComposeSet<> none{};
        std::size_t written = 0;
        auto emit = [&](char* destination) noexcept {
            return slack_div == 0 ? write_compact_wire<true>(destination, limit, root, 0, none)
                                  : write_compact_wire<false>(destination, limit, root, slack_div, none);
        };
#if defined(__cpp_lib_string_resize_and_overwrite) && __cpp_lib_string_resize_and_overwrite >= 202110L
        out.resize_and_overwrite(room, [&](char* destination, std::size_t) noexcept {
            written = emit(destination);
            return written;
        });
#else
        out.resize(room);
        written = emit(out.data());
        out.resize(written);
#endif
        return written != 0;
    }

    template<class T>
    XBUFFER_DETAIL_NOINLINE vstatus VerifiedPathsAccess::save_compact_into_v(XBufferCore& source, std::string& out,
                                                                             XCompactOptions options) {
        static_assert(compact_direct_supported<T>(),
            "save_compact<T>(): every stored type must be at most 8-byte aligned");
        const auto token = identity(source);
        XBufferCore* current = nullptr;
        XBUFFER_VTRY(owner_v(token, current));
        auto check_alias = [&](XBufferCore& candidate) -> vstatus { return compact_check_alias_v(out, candidate); };
        XBUFFER_VTRY(check_alias(*current));
        XWireHeader h{};
        XBUFFER_VTRY(header_v<T, compact_rebuilds_directory>(*current, h));
        XBUFFER_VTRY(owner_v(token, current)); // header may have recomputed the free table
        XBUFFER_VTRY(check_alias(*current));
        const ComposeSet<> none{};
        auto write = [&](XBufferCore& core, std::size_t capacity) -> std::size_t {
            const auto limit = compact_wire_limit(capacity);
            if (limit == 0) return 0;
            const T& root = *find_root<T>(core);
            std::size_t written = 0;
            auto emit = [&](char* destination) noexcept {
                return options.slack_div == 0
                    ? write_compact_wire<true>(destination, limit, root, 0, none)
                    : write_compact_wire<false>(destination, limit, root, options.slack_div, none);
            };
#if defined(__cpp_lib_string_resize_and_overwrite) && __cpp_lib_string_resize_and_overwrite >= 202110L
            out.resize_and_overwrite(capacity, [&](char* destination, std::size_t) noexcept {
                written = emit(destination);
                return written;
            });
#else
            out.resize(capacity);
            written = emit(out.data());
            out.resize(written);
#endif
            return written;
        };
        // The tight payload is never larger than the source's used bytes:
        // each live block shrinks to its size, holes vanish. With slack it
        // can be larger: an output with room is written without measuring,
        // otherwise the payload is measured first (a walk of the heads).
        auto bound = std::size_t(h.used_bytes);
        if (options.slack_div != 0 || sizeof(XWireHeader) + bound - XWIRE_PAYLOAD_BEGIN <= out.capacity()) {
            if (write(*current, out.capacity()) != 0) return vok();
        }
        if (options.slack_div != 0) {
            bound = measure_compact(*find_root<T>(*current), (std::numeric_limits<std::uint32_t>::max)(),
                                    options.slack_div);
            if (bound == 0)
                XBUFFER_VFAIL(XException, XErrc::capacity_exceeded,
                              "save_compact_into: compact payload exceeds the wire limit");
        }
        const auto size = sizeof(XWireHeader) + bound - XWIRE_PAYLOAD_BEGIN;
        if (size > out.max_size())
            XBUFFER_VFAIL_STD(std::length_error, XErrc::length_error,
                              "save_compact_into: output size exceeds string limit");
        if (size > out.capacity()) {
            // Only output-allocation/callback boundary. With slack the next
            // save tries the existing capacity first: leave headroom.
            out.reserve(options.slack_div == 0 ? size : size + (std::min)(size / 8, out.max_size() - size));
            XBUFFER_VTRY(owner_v(token, current));
            XBUFFER_VTRY(check_alias(*current));
            const auto used = std::size_t(h.used_bytes);
            XBUFFER_VTRY(header_v<T, compact_rebuilds_directory>(*current, h));
            if (std::size_t(h.used_bytes) != used)
                XBUFFER_VFAIL(XException, XErrc::invalid_state,
                              "save_compact_into: source changed beyond prepared output capacity");
        }
        if (write(*current, out.capacity()) == 0)
            XBUFFER_VFAIL(XException, XErrc::capacity_exceeded,
                          "save_compact_into: source graph exceeds its payload");
        return vok();
    }

    template<class T>
    XBUFFER_DETAIL_NOINLINE void VerifiedPathsAccess::save_compact_into(XBufferCore& source, std::string& out,
                                                                        XCompactOptions options) {
        XBUFFER_VREQUIRE(save_compact_into_v<T>(source, out, options));
    }

    template<class T, class... M>
    vstatus VerifiedPathsAccess::save_composed_into_v(XBufferCore& source, std::string& out, XCompactOptions options,
                                                      const XAssign<M>&... assigns) {
        static_assert(member_types_explained_v<T> && is_wire_admitted_v<T>,
            "XBuffer: T cannot be sent or received: it is not an admitted wire type. The other errors "
            "of this build say why (a member type, a base class, the layout, or a missing field list).");
#ifdef XBUFFER_REJECT_IMPLICIT_PADDING
        static_assert(!has_implicit_padding_v<T>,
            "XBUFFER_REJECT_IMPLICIT_PADDING: the wire type has implicit padding (threat model T5/P3)");
#endif
        static_assert(compact_direct_supported<T>(),
            "save_compact<T>(): every stored type must be at most 8-byte aligned");
        // An output inside the draft's storage is rejected untouched; after
        // any other failure out is empty, so a caller that swallows the
        // error cannot send a partial wire.
        bool out_aliases = false;
        auto check_alias = [&](XBufferCore& candidate) -> vstatus {
            if (out.capacity() == (std::numeric_limits<std::size_t>::max)())
                XBUFFER_VFAIL_STD(std::length_error, XErrc::length_error,
                                  "save_compact_into: output capacity overflows alias range");
            if (verified_paths_intersect(&out, sizeof(out), candidate.get_address(), candidate.get_size()) ||
                verified_paths_intersect(out.data(), out.capacity() + 1, candidate.get_address(), candidate.get_size())) {
                out_aliases = true;
                XBUFFER_VFAIL(XException, XErrc::invalid_state, "save_compact_into: output aliases source storage");
            }
            return vok();
        };
        XBUFFER_ROLLBACK_BEGIN
            XBUFFER_VTRY(check_alias(source));
            // Entry checks, before any byte is written.
            const auto* arena = source.arena();
            if (!arena || arena->magic != XBufferCore::image_magic)
                XBUFFER_VFAIL(XException, XErrc::invalid_payload_header, "verified paths: payload header mismatch");
            if (arena->used_end < XBufferCore::min_payload_size() ||
                arena->used_end > source.get_size() || arena->used_end > XBufferCore::MAX_PAYLOAD)
                XBUFFER_VFAIL(XException, XErrc::invalid_payload_header, "verified paths: payload used_end out of range");
            const T* root = find_root<T>(source);
            {
                const auto* begin = reinterpret_cast<const char*>(root);
                const std::pair<const char*, std::size_t> ranges[] = {
                    {reinterpret_cast<const char*>(assigns.target), sizeof(M)}...};
                for (std::size_t i = 0; i < sizeof...(M); ++i) {
                    const auto [p, n] = ranges[i];
                    if (p < begin || p > begin + sizeof(T) || n > std::size_t(begin + sizeof(T) - p))
                        XBUFFER_VFAIL(XException, XErrc::invalid_argument,
                                      "save_compact_into: assignment target is not inside the root");
                    for (std::size_t j = 0; j < i; ++j)
                        if (verified_paths_intersect(p, n, ranges[j].first, ranges[j].second))
                            XBUFFER_VFAIL(XException, XErrc::invalid_argument,
                                          "save_compact_into: assignment targets overlap");
                }
            }
            const ComposeSet<M...> set{std::tuple<const XAssign<M>&...>(assigns...)};
            if (compose_count(*root, set) != sizeof...(M))
                XBUFFER_VFAIL(XException, XErrc::invalid_argument,
                              "save_compact_into: assignment target is not a member subobject of the root "
                              "(an element of a container cannot be a target)");

            constexpr std::size_t kMaxLimit = XBufferCore::MAX_PAYLOAD;
            auto write = [&](const T& from, std::size_t capacity) -> std::size_t {
                const auto limit = compact_wire_limit(capacity);
                if (limit == 0) return 0;
                std::size_t written = 0;
                auto emit = [&](char* destination) noexcept {
                    return options.slack_div == 0
                        ? write_compact_wire<true>(destination, limit, from, 0, set)
                        : write_compact_wire<false>(destination, limit, from, options.slack_div, set);
                };
#if defined(__cpp_lib_string_resize_and_overwrite) && __cpp_lib_string_resize_and_overwrite >= 202110L
                out.resize_and_overwrite(capacity, [&](char* destination, std::size_t) noexcept {
                    written = emit(destination);
                    return written;
                });
#else
                out.resize(capacity);
                written = emit(out.data());
                out.resize(written);
#endif
                return written;
            };
            // Fast path: a reused output usually has room. Writing allocates
            // nothing and runs no host callback, so nothing can move.
            if (write(*root, out.capacity()) == 0) {
                // Measure, reserve (the only allocation/callback boundary), and
                // write again against the re-resolved owner. Targets are
                // addresses in the draft: if the draft moved, they are stale.
                const auto token = identity(source);
                const auto bound = measure_composed(*root, kMaxLimit, options.slack_div, set);
                if (bound == 0)
                    XBUFFER_VFAIL(XException, XErrc::capacity_exceeded,
                                  "save_compact_into: composed payload exceeds the wire limit");
                const auto size = sizeof(XWireHeader) + bound - XWIRE_PAYLOAD_BEGIN;
                if (size > out.max_size())
                    XBUFFER_VFAIL_STD(std::length_error, XErrc::length_error,
                                      "save_compact_into: output size exceeds string limit");
                // Headroom, so a reused output takes the fast path again when the
                // next message is a little larger.
                out.reserve(size + (std::min)(size / 8, out.max_size() - size));
                XBufferCore* current = nullptr;
                XBUFFER_VTRY(owner_v(token, current));
                XBUFFER_VTRY(check_alias(*current));
                if (find_root<T>(*current) != root)
                    XBUFFER_VFAIL(XException, XErrc::invalid_state,
                                  "save_compact_into: the draft moved while the output was allocated");
                if (write(*root, out.capacity()) == 0)
                    XBUFFER_VFAIL(XException, XErrc::invalid_state,
                                  "save_compact_into: source changed beyond prepared output capacity");
            }
        XBUFFER_ROLLBACK_END(if (!out_aliases) out.clear())
        return vok();
    }

    template<class T, class... M>
    void VerifiedPathsAccess::save_composed_into(XBufferCore& source, std::string& out, XCompactOptions options,
                                                 const XAssign<M>&... assigns) {
        XBUFFER_VREQUIRE(save_composed_into_v<T>(source, out, options, assigns...));
    }

    // ---- Compact wires into caller storage: save_compact_into(std::span<char>)
    // and save_compact_at (experimental), and the composing
    // save_compact_into of self-check builds. Unlike the string forms above
    // they check every input against the output: the writer reads the
    // draft, each assignment, its source and every block below the source.

    // Whether a block the compact writer reads below `src` meets the n
    // bytes at p: a heap string's n + 1 bytes and a vector's live bytes,
    // each padded to 8 (direct_string, direct_vector).
    template <class U>
    bool compact_reads_meet(const U& src, const void* p, std::size_t n) noexcept;
    template <class U, std::size_t N>
    bool compact_member_reads_meet(const U& src, const void* p, std::size_t n) noexcept {
        using member = schema::member_t<U, N>;
        if constexpr (compact_has_heads<typename member::type>()) return compact_reads_meet(member::get(src), p, n);
        else return false;
    }
    template <class U>
    bool compact_reads_meet(const U& src, const void* p, std::size_t n) noexcept {
        using C = std::remove_cv_t<U>;
        if constexpr (!compact_has_heads<C>()) {
            return false;
        } else if constexpr (is_fixed_string_v<C>) {
            const auto& text = static_cast<const XString&>(src);
            const auto k = text.size();
            return k > XString::inline_max &&
                   verified_paths_intersect(text.data(), (std::size_t(k) + 8u) & ~std::size_t(7u), p, n);
        } else if constexpr (is_fixed_vector_v<C>) {
            using E = typename C::value_type;
            const auto& v = static_cast<const XVectorCore<E>&>(src);
            const auto k = v.size_;
            if (k == 0) return false;
            const E* elements = v.data();
            if (verified_paths_intersect(elements, (std::size_t(k) * sizeof(E) + 7u) & ~std::size_t(7u), p, n))
                return true;
            if constexpr (compact_has_heads<E>()) {
                for (std::uint32_t i = 0; i < k; ++i)
                    if (compact_reads_meet(elements[i], p, n)) return true;
            }
            return false;
        } else if constexpr (std::is_array_v<C>) {
            for (std::size_t i = 0; i < std::extent_v<C>; ++i)
                if (compact_reads_meet(src[i], p, n)) return true;
            return false;
        } else {
            bool met = false;
            static_for<schema::member_count_v<C>>([&](auto index) {
                met = met || compact_member_reads_meet<C, decltype(index)::value>(src, p, n);
            });
            return met;
        }
    }

    // Whether the n bytes at p meet an assignment: the XAssign itself, its
    // source object or a block below the source.
    template <class... M>
    bool compact_assignments_meet(const void* p, std::size_t n, const XAssign<M>&... assigns) noexcept {
        const auto meets = [&]<class U>(const XAssign<U>& a) {
            if (verified_paths_intersect(&a, sizeof(a), p, n)) return true;
            if (!a.source) return false;   // reported by compact_assignments_v
            return verified_paths_intersect(a.source, sizeof(U), p, n) || compact_reads_meet(*a.source, p, n);
        };
        return (meets(assigns) || ...);
    }

    // The composing forms' rules: every assignment has a source and a
    // target; the targets are inside the root, do not overlap and are
    // member subobjects (save_composed_into_v's messages).
    template <class T, class... M>
    vstatus compact_assignments_v(const T& root, const ComposeSet<M...>& set, const XAssign<M>&... assigns) {
        if constexpr (sizeof...(M) != 0) {
            if (((!assigns.source || !assigns.target) || ...))
                XBUFFER_VFAIL(XException, XErrc::invalid_argument,
                              "save_compact_into: an assignment has no source or no target");
            const auto* begin = reinterpret_cast<const char*>(&root);
            const std::pair<const char*, std::size_t> ranges[] = {
                {reinterpret_cast<const char*>(assigns.target), sizeof(M)}...};
            for (std::size_t i = 0; i < sizeof...(M); ++i) {
                const auto [p, n] = ranges[i];
                if (p < begin || p > begin + sizeof(T) || n > std::size_t(begin + sizeof(T) - p))
                    XBUFFER_VFAIL(XException, XErrc::invalid_argument,
                                  "save_compact_into: assignment target is not inside the root");
                for (std::size_t j = 0; j < i; ++j)
                    if (verified_paths_intersect(p, n, ranges[j].first, ranges[j].second))
                        XBUFFER_VFAIL(XException, XErrc::invalid_argument,
                                      "save_compact_into: assignment targets overlap");
            }
            if (compose_count(root, set) != sizeof...(M))
                XBUFFER_VFAIL(XException, XErrc::invalid_argument,
                              "save_compact_into: assignment target is not a member subobject of the root "
                              "(an element of a container cannot be a target)");
        }
        return vok();
    }

    // The source image a compact save reads: a valid arena of a root T.
    template <class T>
    XBUFFER_DETAIL_INLINE vstatus compact_image_v(const XBufferCore& source) {
        const auto* arena = source.arena();
        if (!arena || arena->magic != XBufferCore::image_magic)
            XBUFFER_VFAIL(XException, XErrc::invalid_payload_header, "verified paths: payload header mismatch");
        if (arena->used_end < compact_root_end<T>() || arena->used_end > source.get_size() ||
            arena->used_end > XBufferCore::MAX_PAYLOAD)
            XBUFFER_VFAIL(XException, XErrc::invalid_payload_header, "verified paths: payload used_end out of range");
        return vok();
    }

    template <class T, class... M>
    XBUFFER_DETAIL_INLINE std::size_t compact_emit(char* out, std::size_t limit, const T& root, std::uint32_t slack_div,
                                                   const ComposeSet<M...>& set) noexcept {
        return slack_div == 0 ? write_compact_wire<true>(out, limit, root, 0, set)
                              : write_compact_wire<false>(out, limit, root, slack_div, set);
    }

    // The string form's output (its object and every character it may
    // hold) against the draft (its object of `object_bytes` and its
    // storage) and the assignments. Before anything is written: a refusal
    // leaves out untouched.
    template<bool At, class... M>
    vstatus VerifiedPathsAccess::compact_output_disjoint_v(const XBufferCore& source, std::size_t object_bytes,
                                                           const std::string& out, const XAssign<M>&... assigns) {
        if (out.capacity() == (std::numeric_limits<std::size_t>::max)())
            XBUFFER_VFAIL_STD(std::length_error, XErrc::length_error,
                              At ? "save_compact_at: output capacity overflows alias range"
                                 : "save_compact_into: output capacity overflows alias range");
        const void* chars = out.data();
        const std::size_t room = out.capacity() + 1;
        const auto meets = [&](const void* p, std::size_t n) {
            return verified_paths_intersect(&out, sizeof(out), p, n) || verified_paths_intersect(chars, room, p, n);
        };
        if (meets(&source, object_bytes) || meets(source.get_address(), source.get_size()))
            XBUFFER_VFAIL(XException, XErrc::invalid_state,
                          At ? "save_compact_at: output aliases source storage"
                             : "save_compact_into: output aliases source storage");
        if constexpr (sizeof...(M) != 0) {
            if (compact_assignments_meet(&out, sizeof(out), assigns...) ||
                compact_assignments_meet(chars, room, assigns...))
                XBUFFER_VFAIL(XException, XErrc::invalid_state,
                              At ? "save_compact_at: output aliases an assignment"
                                 : "save_compact_into: output aliases an assignment");
        }
        return vok();
    }

    template<class T, class... M>
    vstatus VerifiedPathsAccess::save_compact_span_v(XBufferCore& source, std::size_t object_bytes, std::span<char> out,
                                                     XCompactOptions options, std::size_t& size,
                                                     const XAssign<M>&... assigns) {
        static_assert(member_types_explained_v<T> && is_wire_admitted_v<T>,
            "XBuffer: T cannot be sent or received: it is not an admitted wire type. The other errors "
            "of this build say why (a member type, a base class, the layout, or a missing field list).");
#ifdef XBUFFER_REJECT_IMPLICIT_PADDING
        static_assert(!has_implicit_padding_v<T>,
            "XBUFFER_REJECT_IMPLICIT_PADDING: the wire type has implicit padding (threat model T5/P3)");
#endif
        static_assert(compact_direct_supported<T>(),
            "save_compact<T>(): every stored type must be at most 8-byte aligned");
        static_assert(sizeof(XWireHeader) == XWIRE_PAYLOAD_BEGIN);
        if (verified_paths_intersect(out.data(), out.size(), source.get_address(), source.get_size()) ||
            verified_paths_intersect(out.data(), out.size(), &source, object_bytes))
            XBUFFER_VFAIL(XException, XErrc::invalid_state, "save_compact_into: output aliases source storage");
        XBUFFER_VTRY(compact_image_v<T>(source));
        const T& root = *find_root<T>(source);
        const ComposeSet<M...> set{std::tuple<const XAssign<M>&...>(assigns...)};
        XBUFFER_VTRY(compact_assignments_v(root, set, assigns...));
        if constexpr (sizeof...(M) != 0) {
            if (compact_assignments_meet(out.data(), out.size(), assigns...))
                XBUFFER_VFAIL(XException, XErrc::invalid_state, "save_compact_into: output aliases an assignment");
        }
        const auto slack = options.slack_div;
        const auto limit = compact_wire_limit(out.size());
        // Nothing is written before the wire is known to fit. Without
        // assigned containers the blocks are the draft's: a tight block is
        // at most its source block, a slack one at most twice it (three
        // times with divisor 1), so a span of that bound needs no measure.
        bool fits = false;
        if constexpr (!(compact_has_heads<M>() || ...)) {
            const std::uint64_t factor = slack == 0 ? 1u : (slack == 1 ? 3u : 2u);
            fits = std::uint64_t(source.arena()->used_end) * factor <= limit;
        }
        if (!fits) {
            size = measure_composed(root, XBufferCore::MAX_PAYLOAD, slack, set);
            if (size == 0)
                XBUFFER_VFAIL(XException, XErrc::capacity_exceeded,
                              "save_compact_into: compact payload exceeds the wire limit");
            if (size > out.size()) return vok();
        }
        size = compact_emit(out.data(), limit, root, slack, set);
        if (size == 0)
            XBUFFER_VFAIL(XException, XErrc::capacity_exceeded, "save_compact_into: source graph exceeds its payload");
        return vok();
    }

    // Writes at `offset` of out (the caller cut it to offset on failure).
    // First into the storage out already has, without an allocation; on a
    // miss the wire is captured (on the stack, or in a block of its
    // measured size from malloc, which runs no host callback) before out
    // grows, so an allocation callback cannot change what is sent.
    template<bool At, class T, class... M>
    vstatus VerifiedPathsAccess::save_compact_at_v(XBufferCore& source, std::string& out, std::size_t offset,
                                                   XCompactOptions options, const XAssign<M>&... assigns) {
        static_assert(member_types_explained_v<T> && is_wire_admitted_v<T>,
            "XBuffer: T cannot be sent or received: it is not an admitted wire type. The other errors "
            "of this build say why (a member type, a base class, the layout, or a missing field list).");
#ifdef XBUFFER_REJECT_IMPLICIT_PADDING
        static_assert(!has_implicit_padding_v<T>,
            "XBUFFER_REJECT_IMPLICIT_PADDING: the wire type has implicit padding (threat model T5/P3)");
#endif
        static_assert(compact_direct_supported<T>(),
            "save_compact<T>(): every stored type must be at most 8-byte aligned");
        static_assert(sizeof(XWireHeader) == XWIRE_PAYLOAD_BEGIN);
        XBUFFER_VTRY(compact_image_v<T>(source));
        const T& root = *find_root<T>(source);
        const ComposeSet<M...> set{std::tuple<const XAssign<M>&...>(assigns...)};
        XBUFFER_VTRY(compact_assignments_v(root, set, assigns...));
        const auto slack = options.slack_div;
        std::size_t measured = 0;
        std::size_t tried = 0;   // the room of a first write the wire missed: the wire is longer
#if defined(__cpp_lib_string_resize_and_overwrite) && __cpp_lib_string_resize_and_overwrite >= 202110L
        if (const auto limit = compact_wire_limit(out.capacity() - offset); limit >= compact_root_end<T>()) {
            std::size_t written = 0;
            out.resize_and_overwrite(out.capacity(), [&](char* destination, std::size_t) noexcept {
                written = compact_emit(destination + offset, limit, root, slack, set);
                return offset + written;
            });
            if (written != 0) return vok();
            tried = limit;
        }
#else
        // resize() writes every character it adds: first the characters out
        // has past offset, then, measured, as many as the wire needs.
        if (const auto limit = compact_wire_limit(out.size() - offset); limit >= compact_root_end<T>()) {
            const auto written = compact_emit(out.data() + offset, limit, root, slack, set);
            if (written != 0) {
                out.resize(offset + written);
                return vok();
            }
        }
        measured = measure_composed(root, XBufferCore::MAX_PAYLOAD, slack, set);
        if (measured != 0 && measured <= out.capacity() - offset) {
            out.resize(offset + measured);
            if (compact_emit(out.data() + offset, measured, root, slack, set) == measured) return vok();
            XBUFFER_VFAIL(XException, XErrc::invalid_state,
                          At ? "save_compact_at: source changed while it was written"
                             : "save_compact_into: source changed while it was written");
        }
#endif
        char stack_wire[2048];
        const char* wire = stack_wire;
        const bool may_fit = measured != 0 ? measured <= sizeof(stack_wire) : tried < sizeof(stack_wire);
        std::size_t size = may_fit ? compact_emit(stack_wire, sizeof(stack_wire), root, slack, set) : 0;
        std::unique_ptr<char, decltype(&std::free)> heap(nullptr, &std::free);
        if (size == 0) {
            if (measured == 0) measured = measure_composed(root, XBufferCore::MAX_PAYLOAD, slack, set);
            if (measured == 0)
                XBUFFER_VFAIL(XException, XErrc::capacity_exceeded,
                              At ? "save_compact_at: compact payload exceeds the wire limit"
                                 : "save_compact_into: composed payload exceeds the wire limit");
            if (measured > out.max_size() - offset)
                XBUFFER_VFAIL_STD(std::length_error, XErrc::length_error,
                                  At ? "save_compact_at: output size exceeds string limit"
                                     : "save_compact_into: output size exceeds string limit");
            heap.reset(static_cast<char*>(std::malloc(measured)));
            if (!heap) XBUFFER_VFAIL_BAD_ALLOC();
            size = compact_emit(heap.get(), measured, root, slack, set);
            if (size != measured)
                XBUFFER_VFAIL(XException, XErrc::invalid_state,
                              At ? "save_compact_at: source changed while it was written"
                                 : "save_compact_into: source changed while it was written");
            wire = heap.get();
        }
        if (size > out.max_size() - offset)
            XBUFFER_VFAIL_STD(std::length_error, XErrc::length_error,
                              At ? "save_compact_at: output size exceeds string limit"
                                 : "save_compact_into: output size exceeds string limit");
        // The only allocation and host callback: the wire is already taken.
        // Headroom, so the next wire of about this size fits without one.
        const auto total = offset + size;
        out.resize(offset);
        out.reserve(total + (std::min)(size / 8, out.max_size() - total));
        out.append(wire, size);
        return vok();
    }
}

} // namespace xbuffer
