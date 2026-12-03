#pragma once
// Compiler and platform detection, the attribute macros and the build
// switches with their defaults: every XBuffer header takes them from here.
// C++17; includes only xbuffer_version.hpp (the version macros).
#include "xbuffer_version.hpp"

// ---- Old switch names -----------------------------------------------------------
// The library was XOffsetDatastructure before 2.0.0, and its switches were spelled
// XOFFSET_*. An old -DXOFFSET_...= would now be ignored without a word, so a build that
// still defines one of the documented switches under its old name stops here.
#if defined(XOFFSET_CHECK_SORTED) || defined(XOFFSET_CHECK_UPLINK) || defined(XOFFSET_FORCE_FULL_CHECK) || \
    defined(XOFFSET_HARDENED) || defined(XOFFSET_NO_CONFIG_CHECK) || defined(XOFFSET_NO_EXCEPTIONS) || \
    defined(XOFFSET_PIN_QUARANTINE) || defined(XOFFSET_SAVE_SELF_CHECK) || defined(XOFFSET_SCRUB_ERASED) || \
    defined(XOFFSET_SCRUB_PADDING) || defined(XOFFSET_SCRUB_POPPED) || defined(XOFFSET_SCRUB_RESET) || \
    defined(XOFFSET_SLOT_MAX_BYTES) || defined(XOFFSET_SLOT_RETAIN_BYTES) || defined(XOFFSET_SYNC_CHECKS) || \
    defined(XOFFSET_THREAD_CACHES) || defined(XOFFSET_USE_PMR) || defined(XOFFSET_DEFAULT_MAXIMUM_CAPACITY) || \
    defined(XOFFSET_OWNER_MAP_SHARED) || defined(XOFFSET_REJECT_IMPLICIT_PADDING) || \
    defined(XOFFSET_SCHEMA_BACKEND_DESCRIBE)
#  error "XBuffer: a switch is defined under its old name XOFFSET_*; the library is XBuffer since 2.0.0 and the switch is now XBUFFER_* (same suffix, CHANGELOG 'Renamed to XBuffer')"
#endif

// ---- Platform ---------------------------------------------------------------
// 64-bit little-endian only, with the scalar representation every supported ABI
// shares: xbuffer_arena.hpp refuses anything else at compile time, and there is no
// switch that turns the check off.

#if defined(_WIN32)
// The lean <windows.h>, without min/max: no rpcndr.h (`small`, `hyper`), winsock.h or
// shellapi.h behind a client's back. Both macros are set only for this include; a
// client that needs more includes those headers itself (or <windows.h> first).
#  ifndef WIN32_LEAN_AND_MEAN
#    define WIN32_LEAN_AND_MEAN
#    define XBUFFER_DETAIL_UNDEF_LEAN_AND_MEAN
#  endif
#  ifndef NOMINMAX
#    define NOMINMAX
#    define XBUFFER_DETAIL_UNDEF_NOMINMAX
#  endif
#  include <windows.h>
#  ifdef XBUFFER_DETAIL_UNDEF_LEAN_AND_MEAN
#    undef WIN32_LEAN_AND_MEAN
#    undef XBUFFER_DETAIL_UNDEF_LEAN_AND_MEAN
#  endif
#  ifdef XBUFFER_DETAIL_UNDEF_NOMINMAX
#    undef NOMINMAX
#    undef XBUFFER_DETAIL_UNDEF_NOMINMAX
#  endif
#endif

// ---- Exceptions ---------------------------------------------------------------
// On (the default when the compiler has them): every failure throws; the try_*
// receive entries catch and return the same code and message. Off
// (-fno-exceptions, MSVC /EHs-c-, or -DXBUFFER_NO_EXCEPTIONS=1): the receive
// path returns its first failure up to the try_* entry, and any other failure
// calls the fatal handler.
#if !defined(XBUFFER_NO_EXCEPTIONS)
#  if defined(__cpp_exceptions) || defined(__EXCEPTIONS) || defined(_CPPUNWIND)
#    define XBUFFER_NO_EXCEPTIONS 0
#  else
#    define XBUFFER_NO_EXCEPTIONS 1
#  endif
#endif
#if !XBUFFER_NO_EXCEPTIONS && !(defined(__cpp_exceptions) || defined(__EXCEPTIONS) || defined(_CPPUNWIND))
#  error "XBUFFER_NO_EXCEPTIONS=0 requires a build with exceptions enabled"
#endif

// ---- Attributes ---------------------------------------------------------------
// Forced inlining, and its opposite. COLD also tells GCC and Clang that the
// call is rare (MSVC has only noinline).
#if defined(_MSC_VER) && !defined(__clang__)
#define XBUFFER_DETAIL_INLINE __forceinline
#define XBUFFER_DETAIL_NOINLINE __declspec(noinline)
#define XBUFFER_DETAIL_COLD __declspec(noinline)
#define XBUFFER_DETAIL_LAMBDA_INLINE [[msvc::forceinline]]
#elif defined(__GNUC__) || defined(__clang__)
#define XBUFFER_DETAIL_INLINE inline __attribute__((always_inline))
#define XBUFFER_DETAIL_NOINLINE __attribute__((noinline))
#define XBUFFER_DETAIL_COLD __attribute__((noinline, cold))
// A lambda's call operator inlined (written after its parameter list).
#define XBUFFER_DETAIL_LAMBDA_INLINE __attribute__((always_inline))
#else
#define XBUFFER_DETAIL_INLINE inline
#define XBUFFER_DETAIL_NOINLINE
#define XBUFFER_DETAIL_COLD
#define XBUFFER_DETAIL_LAMBDA_INLINE
#endif
// An empty member that takes no storage. Every compiler on the MSVC ABI (cl,
// and clang-cl or clang with --target=*-windows-msvc) ignores the standard
// spelling and warns about it; they take only the msvc:: one, so both lay the
// member out alike. Keyed on _MSC_VER alone for that reason.
#if defined(_MSC_VER)
#define XBUFFER_DETAIL_NO_UNIQUE_ADDRESS [[msvc::no_unique_address]]
#else
#define XBUFFER_DETAIL_NO_UNIQUE_ADDRESS [[no_unique_address]]
#endif
// A value the optimizer must take as it is, in one register: a pointer that
// several loads use stays one address instead of being selected again for
// each (LLVM folds an offset into a select of a string's two buffers).
#if defined(__GNUC__) || defined(__clang__)
#define XBUFFER_DETAIL_OPAQUE(value) __asm__("" : "+r"(value))
#else
#define XBUFFER_DETAIL_OPAQUE(value) ((void)0)
#endif

// Inlining that GCC 16 does on its own in C++26 mode but not in C++23 (it
// keeps these out of line in push_back: +7% instructions on reloc.hero
// push_back_grow). Forced only for GCC below C++26: C++26 machine code is
// unchanged, and Clang inlines less around them when they are forced.
#if __cplusplus <= 202302L && defined(__GNUC__) && !defined(__clang__)
#define XBUFFER_DETAIL_INLINE_GCC_BELOW_26 XBUFFER_DETAIL_INLINE
#else
#define XBUFFER_DETAIL_INLINE_GCC_BELOW_26
#endif

// Forced inlining for Clang only, where its inline cost model stops at a
// function that GCC still inlines (the flat map and set erase).
#if defined(__clang__)
#define XBUFFER_DETAIL_INLINE_CLANG XBUFFER_DETAIL_INLINE
#else
#define XBUFFER_DETAIL_INLINE_CLANG inline
#endif

// Kept out of line for Clang only, where inlining a function can make Clang
// keep its caller out of line in turn (assign_trivial_copy); GCC inlines both.
#if defined(__clang__)
#define XBUFFER_DETAIL_NOINLINE_CLANG XBUFFER_DETAIL_NOINLINE
#else
#define XBUFFER_DETAIL_NOINLINE_CLANG inline
#endif

// Forced inlining for MSVC only, where its inline cost model stops at flat-map
// insert/erase helpers that GCC and Clang already inline.
#if defined(_MSC_VER) && !defined(__clang__)
#define XBUFFER_DETAIL_INLINE_MSVC XBUFFER_DETAIL_INLINE
#else
#define XBUFFER_DETAIL_INLINE_MSVC inline
#endif

// Forced inlining only without exceptions (the inline-string check of the
// wire validation; see validate_wire_element).
#if XBUFFER_NO_EXCEPTIONS
#define XBUFFER_DETAIL_INLINE_NO_EXCEPTIONS XBUFFER_DETAIL_INLINE
#else
#define XBUFFER_DETAIL_INLINE_NO_EXCEPTIONS inline
#endif

// A cache prefetch hint for reading (rw 0) or writing (rw 1). PREFETCH is
// emitted by GCC and Clang only; PREFETCH_WITH_MSVC also by MSVC on x64 (the
// delta and receiver loops).
#if defined(__GNUC__) || defined(__clang__)
#define XBUFFER_DETAIL_PREFETCH(p, rw) __builtin_prefetch((p), (rw))
#define XBUFFER_DETAIL_PREFETCH_WITH_MSVC(p, rw) __builtin_prefetch((p), (rw))
#elif defined(_MSC_VER) && (defined(_M_X64) || defined(_M_AMD64))
#include <intrin.h>
#define XBUFFER_DETAIL_PREFETCH(p, rw) ((void)(p))
#define XBUFFER_DETAIL_PREFETCH_WITH_MSVC(p, rw) \
    ((rw) ? _m_prefetchw(const_cast<void*>(static_cast<const void*>(p))) \
          : _mm_prefetch(reinterpret_cast<const char*>(p), _MM_HINT_T0))
#else
#define XBUFFER_DETAIL_PREFETCH(p, rw) ((void)(p))
#define XBUFFER_DETAIL_PREFETCH_WITH_MSVC(p, rw) ((void)(p))
#endif

// An assumption the optimizer may use.
#if defined(_MSC_VER) && !defined(__clang__)
#define XBUFFER_DETAIL_ASSUME(x) __assume(x)
#elif defined(__clang__)
#define XBUFFER_DETAIL_ASSUME(x) __builtin_assume(x)
#elif defined(__GNUC__)
// Not [[assume]]: GCC outlines its expression and passes the address of the
// enclosing object, which keeps a proxy in memory (dead stores every op).
#define XBUFFER_DETAIL_ASSUME(x) do { if (!(x)) __builtin_unreachable(); } while (0)
#else
#define XBUFFER_DETAIL_ASSUME(x) ((void)0)
#endif

// Branch hints for the headers of the C++17 OS layer (XBuffer::storage:
// this header, xbuffer_version.hpp, xbuffer_error.hpp, xbuffer_slot_storage.hpp,
// xbuffer_virtual_memory.hpp). C++17 compilers warn about the C++20
// attributes (MSVC C5051, Clang -Wc++20-attribute-extensions), so those
// headers spell them through these macros, never raw.
#if defined(__cplusplus) && __cplusplus >= 202002L
#  define XBUFFER_DETAIL_LIKELY [[likely]]
#  define XBUFFER_DETAIL_UNLIKELY [[unlikely]]
#else
#  define XBUFFER_DETAIL_LIKELY
#  define XBUFFER_DETAIL_UNLIKELY
#endif

// A loop that usually runs one to three times: no vector code (its prologue
// and epilogue cost more than the loop).
#if !defined(XBUFFER_DETAIL_NOVECTOR)
#  if defined(__clang__)
#    define XBUFFER_DETAIL_NOVECTOR _Pragma("clang loop vectorize(disable)")
#  elif defined(__GNUC__) && __GNUC__ >= 14
#    define XBUFFER_DETAIL_NOVECTOR _Pragma("GCC novector")
#  elif defined(_MSC_VER)
#    define XBUFFER_DETAIL_NOVECTOR __pragma(loop(no_vector))
#  else
#    define XBUFFER_DETAIL_NOVECTOR
#  endif
#endif

// [[indeterminate]] (C++26) where the compiler has it: an automatic variable
// whose bytes are written before they are read does not get the erroneous-
// behaviour fill (GCC 16 zeroes it; Clang without the attribute does not).
#if defined(__has_cpp_attribute)
#if __has_cpp_attribute(indeterminate)
#define XBUFFER_INDETERMINATE [[indeterminate]]
#endif
#endif
#ifndef XBUFFER_INDETERMINATE
#define XBUFFER_INDETERMINATE
#endif

// ---- Hardening switches (docs/V2_THREAT_MODEL.md, section 4.1) -----------
// The measures below cost time on the mutate and send paths and guard only
// against stale bytes on the wire (threat T5) or against a caller's own
// mistake, so each is OFF unless a build asks for it: -DXBUFFER_<NAME>=1 for
// one, -DXBUFFER_HARDENED=1 for every one the build does not set itself.
// They change inline functions: define them the same way in every
// translation unit of a program (a program that does not fails to link:
// see "Configuration check" at the end of this file).
// save_compact writes no holes and zeroes container slack and string tails,
// with or without them; it copies the implicit padding of records as it is
// (docs/V2_THREAT_MODEL.md, T5).
//   XBUFFER_SCRUB_POPPED     M4: pop_back() zeroes the removed element.
//   XBUFFER_SCRUB_ERASED     M4: clear(), a shrinking resize(), erase and a
//                            shorter assignment zero the bytes they vacate.
//   XBUFFER_SCRUB_PADDING    M6: implicit padding inside stored elements is
//                            zeroed when the library constructs or copies them.
//   XBUFFER_PIN_QUARANTINE   a block retired inside an edit() / read() scope
//                            is not reused before the scope closes, so a plain
//                            reference the operation invalidated still reads
//                            its old bytes. Inside any pin scope the image,
//                            delta and clone entries refuse with borrowed
//                            (XBufferCore::refuse_pinned_emit); save_compact
//                            and the scoped checkpoints (try_checkpoint,
//                            XSaveOptions / XDeltaOptions::scoped_checkpoint)
//                            are allowed.
//   XBUFFER_SAVE_SELF_CHECK  save_verified(_into) re-checks the arena header
//                            and that the output does not overlap the source.
//   XBUFFER_SCRUB_RESET      reset() zeroes the payload it discards. Off: the
//                            old bytes stay past the new used_end and the next
//                            content's blocks start with them (a block's slack
//                            and padding then carry the previous content).
// Not a switch, because deltas rely on it (a hole's bytes are zero on both
// sides): a retired block is always zeroed (M3).
//
// A precondition check, off by default for the same reason, on in builds
// without NDEBUG as well:
//   XBUFFER_CHECK_SORTED     XMap / XSet assign_sorted() check that their
//                            input is strictly ascending and throw
//                            XErrc::invalid_argument, the container unchanged,
//                            when it is not. Off: an unsorted input gives a
//                            container whose lookups miss.
//
// One check is a switch that is ON by default, because without
// it any client can make a server read or write outside the wire:
//   XBUFFER_CHECK_UPLINK     XReceiver<XLink::from_client> checks by default
//                            (bounds for view(), full for a mutable result)
//                            and refuses XCheck::admit. -DXBUFFER_CHECK_UPLINK=0,
//                            for a deployment whose clients are its own code
//                            over a protected transport: a client link
//                            defaults to XCheck::admit like the trusted links;
//                            XCheck::bounds and XCheck::full remain per call.
//                            XBUFFER_HARDENED does not change it.
#ifndef XBUFFER_HARDENED
#  define XBUFFER_HARDENED 0
#endif
#ifndef XBUFFER_SCRUB_POPPED
#  define XBUFFER_SCRUB_POPPED XBUFFER_HARDENED
#endif
#ifndef XBUFFER_SCRUB_ERASED
#  define XBUFFER_SCRUB_ERASED XBUFFER_HARDENED
#endif
#ifndef XBUFFER_SCRUB_PADDING
#  define XBUFFER_SCRUB_PADDING XBUFFER_HARDENED
#endif
#ifndef XBUFFER_PIN_QUARANTINE
#  define XBUFFER_PIN_QUARANTINE XBUFFER_HARDENED
#endif
#ifndef XBUFFER_SAVE_SELF_CHECK
#  define XBUFFER_SAVE_SELF_CHECK XBUFFER_HARDENED
#endif
#ifndef XBUFFER_SCRUB_RESET
#  define XBUFFER_SCRUB_RESET XBUFFER_HARDENED
#endif
#ifndef XBUFFER_CHECK_UPLINK
#  define XBUFFER_CHECK_UPLINK 1
#endif
#ifndef XBUFFER_CHECK_SORTED
#  if XBUFFER_HARDENED || !defined(NDEBUG)
#    define XBUFFER_CHECK_SORTED 1
#  else
#    define XBUFFER_CHECK_SORTED 0
#  endif
#endif

// ---- Debug checks -------------------------------------------------------------
// On by default in builds without NDEBUG.
//   XBUFFER_SYNC_CHECKS           the shared publisher's internal consistency checks,
//                                 and on the receiver a stream state used with
//                                 another target or a scratch used by two applies.
//   XBUFFER_MOVE_OWNERSHIP_CHECKS a move assignment that steals a container's
//                                 tree first excludes that either head lies
//                                 inside the other's tree; release builds rely
//                                 on the caller not moving a container into
//                                 (or out of) its own subobject.
#if !defined(XBUFFER_SYNC_CHECKS)
#  if defined(NDEBUG)
#    define XBUFFER_SYNC_CHECKS 0
#  else
#    define XBUFFER_SYNC_CHECKS 1
#  endif
#endif
#if !defined(XBUFFER_MOVE_OWNERSHIP_CHECKS)
#  if defined(NDEBUG)
#    define XBUFFER_MOVE_OWNERSHIP_CHECKS 0
#  else
#    define XBUFFER_MOVE_OWNERSHIP_CHECKS 1
#  endif
#endif
// XReceiver: every admit runs the full check instead (a sender bug is then
// rejected rather than used). Also on under AddressSanitizer or ThreadSanitizer.
#ifndef XBUFFER_FORCE_FULL_CHECK
#  if !defined(NDEBUG) || defined(__SANITIZE_ADDRESS__) || defined(__SANITIZE_THREAD__)
#    define XBUFFER_FORCE_FULL_CHECK 1
#  elif defined(__has_feature)
#    if __has_feature(address_sanitizer) || __has_feature(thread_sanitizer)
#      define XBUFFER_FORCE_FULL_CHECK 1
#    endif
#  endif
#  ifndef XBUFFER_FORCE_FULL_CHECK
#    define XBUFFER_FORCE_FULL_CHECK 0
#  endif
#endif

// ---- Per-thread caches -----------------------------------------------------
// Per-thread caches (this slab's free lists and the owner cache in
// xbuffer.hpp). Each keeps a trivial thread_local
// flag that its nontrivial cache clears on thread exit, so late destructors
// take the global path. GCC on MinGW and Cygwin emulates TLS (emutls): a
// thread's TLS blocks can be freed before its thread_local destructors run,
// and a TLS access from such a destructor gets a fresh block, so neither the
// cache nor the flag is reliable there. Those targets get no per-thread
// caches; every path uses the global structures. Clang on MinGW uses native
// TLS and keeps them.
#ifndef XBUFFER_THREAD_CACHES
#  if (defined(__MINGW32__) || defined(__CYGWIN__)) && defined(__GNUC__) && !defined(__clang__)
#    define XBUFFER_THREAD_CACHES 0
#  else
#    define XBUFFER_THREAD_CACHES 1
#  endif
#endif

// ---- Validation scratch memory resource (optional std::pmr) ----------------
// Wire verification only needs a polymorphic allocate/deallocate hook when a
// payload exceeds the 32 KiB inline granule bitmap and no retained scratch is
// passed. Apple's system libc++ exports std::pmr symbols only from macOS 14 /
// iOS 17 / tvOS 17 / watchOS 10; on older Apple deployment targets (or when
// -DXBUFFER_USE_PMR=0 is set), XBuffer uses a header-only XMemoryResource
// backed by global operator new/delete with no <memory_resource> dependency.
#if defined(__APPLE__)
#  include <version>
#  if defined(_LIBCPP_HAS_VENDOR_AVAILABILITY_ANNOTATIONS)
#    define XBUFFER_DETAIL_APPLE_SYSTEM_LIBCXX _LIBCPP_HAS_VENDOR_AVAILABILITY_ANNOTATIONS
#  elif defined(_LIBCPP_VERSION) && !defined(_LIBCPP_HAS_NO_VENDOR_AVAILABILITY_ANNOTATIONS)
#    define XBUFFER_DETAIL_APPLE_SYSTEM_LIBCXX 1
#  else
#    define XBUFFER_DETAIL_APPLE_SYSTEM_LIBCXX 0
#  endif
#else
#  define XBUFFER_DETAIL_APPLE_SYSTEM_LIBCXX 0
#endif

#if XBUFFER_DETAIL_APPLE_SYSTEM_LIBCXX && ( \
    (defined(__ENVIRONMENT_MAC_OS_X_VERSION_MIN_REQUIRED__) && __ENVIRONMENT_MAC_OS_X_VERSION_MIN_REQUIRED__ < 140000) || \
    (defined(__ENVIRONMENT_IPHONE_OS_VERSION_MIN_REQUIRED__) && __ENVIRONMENT_IPHONE_OS_VERSION_MIN_REQUIRED__ < 170000) || \
    (defined(__ENVIRONMENT_TV_OS_VERSION_MIN_REQUIRED__) && __ENVIRONMENT_TV_OS_VERSION_MIN_REQUIRED__ < 170000) || \
    (defined(__ENVIRONMENT_WATCH_OS_VERSION_MIN_REQUIRED__) && __ENVIRONMENT_WATCH_OS_VERSION_MIN_REQUIRED__ < 100000))
#  define XBUFFER_DETAIL_APPLE_PMR_AVAILABLE 0
#else
#  define XBUFFER_DETAIL_APPLE_PMR_AVAILABLE 1
#endif

#if !defined(XBUFFER_USE_PMR)
#  if !XBUFFER_DETAIL_APPLE_PMR_AVAILABLE
#    define XBUFFER_USE_PMR 0
#  elif defined(__has_include)
#    if __has_include(<memory_resource>)
#      define XBUFFER_USE_PMR 1
#    else
#      define XBUFFER_USE_PMR 0
#    endif
#  else
#    define XBUFFER_USE_PMR 1
#  endif
#endif

#if XBUFFER_USE_PMR && !XBUFFER_DETAIL_APPLE_PMR_AVAILABLE
#  error "XBUFFER_USE_PMR=1 needs macOS 14 / iOS 17 / tvOS 17 / watchOS 10 or newer (std::pmr in the Apple system libc++); omit XBUFFER_USE_PMR or set -DXBUFFER_USE_PMR=0 for older Apple targets"
#endif

// Floating-point std::to_chars is exported by Apple's system libc++ starting
// from macOS 13.3 / iOS 16.3 / tvOS 16.3 / watchOS 9.4.
#if XBUFFER_DETAIL_APPLE_SYSTEM_LIBCXX && ( \
    (defined(__ENVIRONMENT_MAC_OS_X_VERSION_MIN_REQUIRED__) && __ENVIRONMENT_MAC_OS_X_VERSION_MIN_REQUIRED__ < 130300) || \
    (defined(__ENVIRONMENT_IPHONE_OS_VERSION_MIN_REQUIRED__) && __ENVIRONMENT_IPHONE_OS_VERSION_MIN_REQUIRED__ < 160300) || \
    (defined(__ENVIRONMENT_TV_OS_VERSION_MIN_REQUIRED__) && __ENVIRONMENT_TV_OS_VERSION_MIN_REQUIRED__ < 160300) || \
    (defined(__ENVIRONMENT_WATCH_OS_VERSION_MIN_REQUIRED__) && __ENVIRONMENT_WATCH_OS_VERSION_MIN_REQUIRED__ < 90400))
#  define XBUFFER_DETAIL_TO_CHARS_FLOAT 0
#else
#  define XBUFFER_DETAIL_TO_CHARS_FLOAT 1
#endif

// ---- Storage sizes -----------------------------------------------------------
// The slot slab, the relocating reservation and the retired-block discard
// (xbuffer_slot_storage.hpp, xbuffer_arena.hpp; docs/USER_GUIDE.md 3.4).
#ifndef XBUFFER_SLOT_MAX_BYTES
#  define XBUFFER_SLOT_MAX_BYTES (256u * 1024u)
#endif
#ifndef XBUFFER_RELOCATING_RESERVE_BYTES
#  define XBUFFER_RELOCATING_RESERVE_BYTES (1024u * 1024u)
#endif
// Where a relocating buffer goes when its first reservation is full: 0 is a
// reservation of its whole maximum (servers: one move), otherwise that many
// bytes and then doubling (phones, whose address space is small: iOS
// without the extended virtual addressing entitlement has about 7 GiB).
#ifndef XBUFFER_RELOCATE_STEP_BYTES
#  if defined(__ANDROID__)
#    define XBUFFER_RELOCATE_STEP_BYTES (64u * 1024u * 1024u)
#  elif defined(__APPLE__)
#    include <TargetConditionals.h>
#    if TARGET_OS_IPHONE
#      define XBUFFER_RELOCATE_STEP_BYTES (16u * 1024u * 1024u)
#    else
#      define XBUFFER_RELOCATE_STEP_BYTES 0u
#    endif
#  else
#    define XBUFFER_RELOCATE_STEP_BYTES 0u
#  endif
#endif
#ifndef XBUFFER_SLOT_RETAIN_BYTES
#  define XBUFFER_SLOT_RETAIN_BYTES (64u * 1024u * 1024u)
#endif
// A retired arena block of at least this many bytes gives its whole pages
// back to the OS instead of being cleared with memset (Linux; 0 disables).
// Arena storage is always private anonymous memory (VM owner or slot), so the
// pages read back as zero, which is what the M3 hole rule needs.
#ifndef XBUFFER_RETIRE_DISCARD_BYTES
#  define XBUFFER_RETIRE_DISCARD_BYTES (16u * 1024u)
#endif

// The switches as constants: code tests them with if constexpr, so each
// switch has one #if (its definition above).
namespace xbuffer::detail {
inline constexpr bool scrub_popped = XBUFFER_SCRUB_POPPED != 0;
inline constexpr bool scrub_erased = XBUFFER_SCRUB_ERASED != 0;
inline constexpr bool scrub_reset = XBUFFER_SCRUB_RESET != 0;
inline constexpr bool pin_quarantine = XBUFFER_PIN_QUARANTINE != 0;
inline constexpr bool save_self_check = XBUFFER_SAVE_SELF_CHECK != 0;
inline constexpr bool check_sorted = XBUFFER_CHECK_SORTED != 0;
} // namespace xbuffer::detail

// ---- Configuration check ------------------------------------------------------
// The switches and sizes above change inline functions and the layout of the
// storage they share, so every translation unit of a program must see the same
// values: when two disagree, the linker keeps one copy of each inline function
// and the other unit silently runs code built for the other configuration (a
// scrub it asked for skipped, a slot freed to the wrong class). The same holds
// for two XBuffer versions in one program (an ODR violation: the headers of two
// versions define the same inline functions differently), so the version
// (xbuffer_version.hpp: major, minor, patch and the prerelease) is one of the
// values. A program whose units disagree on any of these is refused:
//   ELF (Linux, Android), GCC and Clang: it does not link. Each unit
//     instantiates config_guard<values...>, which defines the hidden symbol
//     XBUFFER_CONFIG_MISMATCH__same_XBuffer_version_and_XBUFFER_switches_in_every_translation_unit
//     inside the instantiation's COMDAT group. Units that agree share one
//     group (the linker keeps one); units that disagree bring two, and the
//     linker reports a duplicate symbol (with LTO: the assembler reports it
//     already defined). The values are template arguments, so 262144u and
//     (256u * 1024u) agree. Costs a one-instruction function and a pointer.
//   MSVC and clang-cl: it does not link. #pragma detect_mismatch, linker
//     error LNK2038 naming the setting (XBUFFER_VERSION for the version). It
//     compares the macro text, so spell a value the same way in every unit.
//     Costs nothing.
//   Mach-O (Apple), whose linker has no COMDAT groups: it stops at startup.
//     Each unit runs one static initializer that compares the address of
//     config_tag<values...>::id with the first unit's and, when they differ,
//     writes "XBuffer configuration mismatch" to stderr and aborts before
//     main.
// Mixed versions are found the same way and with the same message (on ELF:
// the same duplicate symbol).
// Frozen from 2.0.0: every release defines these three names unchanged, the
// ELF symbol above, the MSVC detect_mismatch key "XBUFFER_VERSION" and, on
// Apple, detail::config_first (a hidden inline const char*). Two releases in
// one program are checked against each other only through them: a release
// that renamed one would silently no longer be checked against the others,
// and no test inside one header set can see that (config_check_version_fail
// skews the version within one set).
// Nothing on any data path changes. The check is per linked image (hidden
// symbols): a shared library may use a configuration of its own as long as no
// XBuffer object crosses its boundary. NDEBUG-only checks
// (XBUFFER_CHECK_SORTED, XBUFFER_SYNC_CHECKS, XBUFFER_MOVE_OWNERSHIP_CHECKS,
// XBUFFER_FORCE_FULL_CHECK) are not part of it, so a debug unit may link with
// release units. -DXBUFFER_NO_CONFIG_CHECK=1 leaves it out (GCC on MinGW and
// Cygwin always does).
#define XBUFFER_DETAIL_STR2(...) #__VA_ARGS__
#define XBUFFER_DETAIL_STR(x) XBUFFER_DETAIL_STR2(x)
#if !defined(XBUFFER_NO_CONFIG_CHECK)
#  if (defined(__MINGW32__) || defined(__CYGWIN__)) && !defined(_MSC_VER)
#    define XBUFFER_NO_CONFIG_CHECK 1
#  else
#    define XBUFFER_NO_CONFIG_CHECK 0
#  endif
#endif
#define XBUFFER_DETAIL_CONFIG_VALUES                                                         \
    XBUFFER_SCRUB_POPPED != 0, XBUFFER_SCRUB_ERASED != 0, XBUFFER_SCRUB_PADDING != 0,        \
    XBUFFER_PIN_QUARANTINE != 0, XBUFFER_SAVE_SELF_CHECK != 0, XBUFFER_SCRUB_RESET != 0,     \
    XBUFFER_CHECK_UPLINK != 0, XBUFFER_USE_PMR != 0, XBUFFER_NO_EXCEPTIONS != 0,             \
    XBUFFER_THREAD_CACHES != 0, XBUFFER_SLOT_MAX_BYTES, XBUFFER_RELOCATING_RESERVE_BYTES,    \
    XBUFFER_RELOCATE_STEP_BYTES, XBUFFER_SLOT_RETAIN_BYTES, XBUFFER_RETIRE_DISCARD_BYTES,    \
    XBUFFER_VERSION_MAJOR, XBUFFER_VERSION_MINOR, XBUFFER_VERSION_PATCH,                    \
    XBUFFER_DETAIL_VERSION_PRERELEASE_CODE
#if !XBUFFER_NO_CONFIG_CHECK
#  if defined(_MSC_VER)
#    pragma detect_mismatch("XBUFFER_SCRUB_POPPED", XBUFFER_DETAIL_STR(XBUFFER_SCRUB_POPPED))
#    pragma detect_mismatch("XBUFFER_SCRUB_ERASED", XBUFFER_DETAIL_STR(XBUFFER_SCRUB_ERASED))
#    pragma detect_mismatch("XBUFFER_SCRUB_PADDING", XBUFFER_DETAIL_STR(XBUFFER_SCRUB_PADDING))
#    pragma detect_mismatch("XBUFFER_PIN_QUARANTINE", XBUFFER_DETAIL_STR(XBUFFER_PIN_QUARANTINE))
#    pragma detect_mismatch("XBUFFER_SAVE_SELF_CHECK", XBUFFER_DETAIL_STR(XBUFFER_SAVE_SELF_CHECK))
#    pragma detect_mismatch("XBUFFER_SCRUB_RESET", XBUFFER_DETAIL_STR(XBUFFER_SCRUB_RESET))
#    pragma detect_mismatch("XBUFFER_CHECK_UPLINK", XBUFFER_DETAIL_STR(XBUFFER_CHECK_UPLINK))
#    pragma detect_mismatch("XBUFFER_USE_PMR", XBUFFER_DETAIL_STR(XBUFFER_USE_PMR))
#    pragma detect_mismatch("XBUFFER_NO_EXCEPTIONS", XBUFFER_DETAIL_STR(XBUFFER_NO_EXCEPTIONS))
#    pragma detect_mismatch("XBUFFER_THREAD_CACHES", XBUFFER_DETAIL_STR(XBUFFER_THREAD_CACHES))
#    pragma detect_mismatch("XBUFFER_SLOT_MAX_BYTES", XBUFFER_DETAIL_STR(XBUFFER_SLOT_MAX_BYTES))
#    pragma detect_mismatch("XBUFFER_RELOCATING_RESERVE_BYTES", XBUFFER_DETAIL_STR(XBUFFER_RELOCATING_RESERVE_BYTES))
#    pragma detect_mismatch("XBUFFER_RELOCATE_STEP_BYTES", XBUFFER_DETAIL_STR(XBUFFER_RELOCATE_STEP_BYTES))
#    pragma detect_mismatch("XBUFFER_SLOT_RETAIN_BYTES", XBUFFER_DETAIL_STR(XBUFFER_SLOT_RETAIN_BYTES))
#    pragma detect_mismatch("XBUFFER_RETIRE_DISCARD_BYTES", XBUFFER_DETAIL_STR(XBUFFER_RETIRE_DISCARD_BYTES))
#    pragma detect_mismatch("XBUFFER_VERSION", XBUFFER_VERSION_STRING)
#  elif defined(__APPLE__) && (defined(__GNUC__) || defined(__clang__))
#    include <cstdio>
#    include <cstdlib>
namespace xbuffer::detail {
template <unsigned long long... Values>
struct [[gnu::visibility("hidden")]] config_tag {
    static constexpr char id = 0;
};
[[gnu::visibility("hidden")]] inline const char* config_first = nullptr;
struct config_check {
    explicit config_check(const char* tag) noexcept {
        if (config_first == nullptr) {
            config_first = tag;
        } else if (config_first != tag) {
            std::fputs("XBuffer configuration mismatch: translation units of this program set the "
                       "XBUFFER_ switches or storage sizes differently, or use different XBuffer "
                       "versions (xbuffer_config.hpp, \"Configuration check\")\n", stderr);
            std::abort();
        }
    }
};
// One per translation unit (internal linkage), run before main.
static const config_check config_check_instance{&config_tag<XBUFFER_DETAIL_CONFIG_VALUES>::id};
} // namespace xbuffer::detail
#  elif defined(__GNUC__) || defined(__clang__)
namespace xbuffer::detail {
template <unsigned long long... Values>
[[gnu::used, gnu::noinline]] inline void config_guard() noexcept {
    __asm__(".globl XBUFFER_CONFIG_MISMATCH__same_XBuffer_version_and_XBUFFER_switches_in_every_translation_unit\n\t"
            ".hidden XBUFFER_CONFIG_MISMATCH__same_XBuffer_version_and_XBUFFER_switches_in_every_translation_unit\n"
            "XBUFFER_CONFIG_MISMATCH__same_XBuffer_version_and_XBUFFER_switches_in_every_translation_unit:");
}
[[gnu::used]] inline void (*const config_guard_instance)() noexcept =
    &config_guard<XBUFFER_DETAIL_CONFIG_VALUES>;
} // namespace xbuffer::detail
#  endif
#endif
