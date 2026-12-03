#include "xbuffer.hpp"
#include "xbuffer_receiver.hpp"
#include <algorithm>
#include <array>
#include <cassert>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iostream>
#include <new>
#if defined(_WIN32)
#include <malloc.h>
#endif
#include <stdexcept>
#include <string>
#include <string_view>

namespace host {
inline thread_local long remaining = -1;
inline thread_local void (*callback)() = nullptr;
inline thread_local unsigned calls = 0;
inline thread_local void* arena_allocation = nullptr;
inline thread_local std::size_t arena_bytes = 0;
inline thread_local bool route_arena = false;
}
namespace host {
// The armed failure point counts every replaceable allocation form: an
// over-aligned object (XUntypedBuffer is 64-byte aligned, so is any control block
// holding one) allocates through the align_val_t overloads.
inline void count() {
    if (remaining == 0) {
        remaining = -1;
        ++calls;
        if (auto f = std::exchange(callback, nullptr)) f();
        else throw std::bad_alloc();
    } else if (remaining > 0) --remaining;
}
}
void* operator new(std::size_t n) {
    if (std::exchange(host::route_arena, false)) {
        if (n > host::arena_bytes) throw std::bad_alloc();
        return host::arena_allocation;
    }
    host::count();
    if (auto* p = std::malloc(n ? n : 1)) return p;
    throw std::bad_alloc();
}
void* operator new[](std::size_t n) { return ::operator new(n); }
void operator delete(void* p) noexcept {
    if (p && p==host::arena_allocation) {host::arena_allocation=nullptr;return;}
    std::free(p);
}
void operator delete[](void* p) noexcept { ::operator delete(p); }
void operator delete(void* p, std::size_t) noexcept { ::operator delete(p); }
void operator delete[](void* p, std::size_t) noexcept { ::operator delete(p); }
namespace host {
inline void* aligned_malloc(std::size_t n, std::size_t align) {
    n = (n ? n + align - 1 : align) / align * align;
#if defined(_WIN32)
    return _aligned_malloc(n, align);
#else
    return std::aligned_alloc(align, n);
#endif
}
inline void aligned_free(void* p) {
#if defined(_WIN32)
    _aligned_free(p);
#else
    std::free(p);
#endif
}
}
void* operator new(std::size_t n, std::align_val_t a) {
    host::count();
    if (auto* p = host::aligned_malloc(n, std::size_t(a))) return p;
    throw std::bad_alloc();
}
void* operator new[](std::size_t n, std::align_val_t a) { return ::operator new(n, a); }
void operator delete(void* p, std::align_val_t) noexcept { host::aligned_free(p); }
void operator delete[](void* p, std::align_val_t) noexcept { host::aligned_free(p); }
void operator delete(void* p, std::size_t, std::align_val_t) noexcept { host::aligned_free(p); }
void operator delete[](void* p, std::size_t, std::align_val_t) noexcept { host::aligned_free(p); }

namespace xo = xbuffer;
struct PathsRoot {
    std::uint64_t value{};
    bool enabled{};
    xo::XString name;
    xo::XVector<std::uint8_t> blob;
    xo::XVector<xo::XString> labels;
};
XBUFFER_RECORD_DERIVED(PathsRoot, (), value, enabled, name, blob, labels)
XBUFFER_REGISTER_SCHEMA_NAME(PathsRoot, "test.VerifiedPathsRoot")
// A root type larger than the used image of a buffer of untyped blocks.
struct WideRoot {
    std::array<std::uint64_t, 1024> words{};
};
XBUFFER_RECORD_DERIVED(WideRoot, (), words)
XBUFFER_REGISTER_SCHEMA_NAME(WideRoot, "test.VerifiedPathsWide")

namespace {
void need(bool b, const char* m) { if (!b) throw std::runtime_error(m); }
auto make() {
    auto result = xo::XBuffer<PathsRoot>::create(32768,
        xo::XUntypedBuffer::maximum_capacity(1024 * 1024).with_growth(xo::XGrowPolicy::Automatic));
    auto& r = result.plain_root();r.value = 0x1234567812345678ULL;r.enabled = true;
    r.name = "verified paths";r.blob.resize(80);
    for (std::size_t i=0;i<r.blob.size();++i) r.blob[i]=std::uint8_t(i+1);
    r.labels.push_back("nested");r.labels.push_back("values");return result;
}
void check(const PathsRoot& r) {
    need(r.value==0x1234567812345678ULL && r.enabled && r.name=="verified paths", "root scalars/string differ");
    need(r.blob.size()>=80 && r.labels.size()==2 && r.labels[0]=="nested" && r.labels[1]=="values", "nested fields differ");
    for(std::size_t i=0;i<80;++i) need(r.blob[i]==std::uint8_t(i+1),"blob differs");
}
template<class F> void rejects(F&& operation) {
    bool caught=false;try {operation();}catch(const xo::XException&){caught=true;}
    need(caught,"expected rejection missing");
}

xo::XBufferCore *from{}, *to{};
xo::XBuffer<PathsRoot>* typed{};
void move_owner() { *to=std::move(*from); }
void swap_owner() { from->swap(*to); }
void release_owner() { *from=xo::XBufferCore{}; }
void grow_payload() { typed->plain_root().blob.resize(131072); }
void grow_extent() { need(from->grow(4096),"callback extent growth failed"); }
struct Arm {
    explicit Arm(void(*f)()=nullptr) {host::calls=0;host::callback=f;host::remaining=0;}
    ~Arm() {host::remaining=-1;host::callback=nullptr;}
};

void into_exact_hot_and_oom() {
    auto source=make();auto* base=source.raw().get_address();auto epoch=source.raw().epoch();
    auto* root=&source.plain_root();const auto raw=source.raw().copy_bytes();const auto logical=source.get_size();
    std::string out="original destination value";
    bool oom=false;
    {Arm arm;try{source.save_verified_into(out);}catch(const std::bad_alloc&){oom=true;}}
    need(oom && out=="original destination value" && source.raw().copy_bytes()==raw && source.get_size()==logical,
         "new API output OOM changed value or source");
    source.save_verified_into(out);
    need(out==source.save_verified() && source.raw().get_address()==base && source.raw().epoch()==epoch && &source.plain_root()==root,
         "into differs from exact save_verified V2 bytes or moved owner");
    // Verified saves cut the wire at used_end and leave the logical length.
    need(source.get_size()==logical,"save_verified_into changed the logical length");
    const auto capacity=out.capacity();
    {Arm arm;source.save_verified_into(out);need(host::remaining==0,"hot output capacity allocated");}
    need(out.capacity()==capacity,"hot capacity changed");
    auto loaded=xo::XUntypedBuffer::load_verified<PathsRoot>(out);check(loaded.root<PathsRoot>());
    // The owning save_verified leaves the logical length too, on output OOM
    // and after a successful save.
    auto old=make();const auto old_logical=old.get_size();
    need(old_logical>old.raw().arena()->used_end,"OOM fixture lacks spare extent");
    {Arm arm;bool failed=false;try{(void)old.save_verified();}catch(const std::bad_alloc&){failed=true;}
        need(failed && old.get_size()==old_logical,"save_verified output OOM changed the logical length");}
    need(old.save_verified()==out && old.get_size()==old_logical,"save_verified changed the logical length");
}

void into_owner_callbacks() {
    for(unsigned action=0;action<5;++action) {
        auto source=make();xo::XBufferCore destination;auto other=make();
        from=&source.raw();typed=&source;to=action==1?static_cast<xo::XBufferCore*>(&other.raw()):&destination;
        const auto base=source.raw().get_address();const auto epoch=source.raw().epoch();
        std::string out="unchanged";
        const auto expected=source.save_verified(); // compare valid normalized V2 bytes
        // Force a real empty output allocation, not a capacity hit.
        out=std::string("unchanged");
        auto callback=action==0?move_owner:action==1?swap_owner:action==2?release_owner:action==3?grow_extent:grow_payload;
        bool failed=false;
        {Arm arm(callback);try{source.save_verified_into(out);}catch(const xo::XException&){failed=true;}
            need(host::calls==1,"output allocation callback not exercised exactly once");}
        if(action==2 || action==4) need(failed && out=="unchanged","released/oversized source not rejected atomically");
        else {
            need(!failed && out==expected,"moved/swapped/grown source identity was not re-resolved");
            auto loaded=xo::XUntypedBuffer::load_verified<PathsRoot>(out);check(loaded.root<PathsRoot>());
        }
        if(action==0 || action==1) need(to->get_address()==base,"record did not follow actual moved payload");
        if(action==3) need(source.raw().epoch()==epoch && source.raw().get_address()==base,"in-place callback changed identity unexpectedly");
    }
}

void into_alias_and_unverified() {
    auto source=make();
    auto* raw=source.raw().arena()->allocate_aligned(sizeof(std::string),alignof(std::string));
    auto* alias=std::construct_at(static_cast<std::string*>(raw),"alias");
    rejects([&]{source.save_verified_into(*alias);});need(*alias=="alias","alias rejected after output mutation");
    std::destroy_at(alias);
    {
        // A legal replaceable operator-new route gives string an allocation
        // inside this arena while the string object itself remains external.
        // clear() retains capacity, so testing only size() would miss it.
        std::string external;
        host::arena_allocation=source.raw().arena()->allocate_aligned(2048,alignof(std::max_align_t));
        host::arena_bytes=2048;host::route_arena=true;external.reserve(1024);
        need(external.data()==host::arena_allocation,"custom arena string allocation not used");
        external.clear();need(external.empty() && external.capacity()>=1024,"empty retained-capacity fixture differs");
        const auto before=source.raw().copy_bytes();
        rejects([&]{source.save_verified_into(external);});
        need(external.empty() && source.raw().copy_bytes()==before,"capacity-only alias changed source/output");
    }
    auto unverified=xo::XUntypedBuffer::load_unverified(source.raw().bytes());std::string out="keep";
    rejects([&]{unverified.save_verified_into<PathsRoot>(out);});need(out=="keep","unverified changed output");
}

void revise_owner_value() {
    typed->plain_root().value = 509;
    typed->plain_root().blob[0] = 222;
}

void compact_string_storage(bool framed) {
    const xo::XCompactOptions tight{.slack_div = 0};
    const auto prefix = framed ? std::string("Q\0\3", 3) : std::string{};
    const auto save = [&]<class Buffer, class... Assign>(Buffer& source, std::string& out, std::size_t offset,
            xo::XCompactOptions options, const Assign&... assigns) -> xo::XResult<std::size_t> {
        if (framed) return source.try_save_compact_at(out, offset, options, assigns...);
        auto status = source.try_save_compact_into(out, options, assigns...);
        if (!status) return std::move(status).error();
        return out.size();
    };
    auto draft = make();
    auto donor = make();
    auto& target = draft.plain_root().blob;
    donor.plain_root().blob[0] = 67;
    auto assignment = xo::xassign(target, donor.plain_root().blob);
    auto oracle = draft.clone();
    oracle.plain_root().blob = donor.plain_root().blob;
    const auto want = oracle.save_compact(tight);
    std::string frame = prefix;
    frame.reserve(want.size() + 128);
    const auto* ptr = frame.data();
    {
        Arm arm;
        auto got = save(draft, frame, prefix.size(), tight, assignment);
        need(got && *got == want.size() && host::calls == 0, "compact string with reserved space allocated");
    }
    need(frame == prefix + want && frame.data() == ptr, "reserved string changed storage or wire");
    std::string(prefix + "stale").swap(frame);   // small capacity: the wire needs an allocation
    {
        Arm arm;
        auto bad = save(draft, frame, prefix.size(), tight, assignment);
        need(!bad && bad.code() == xo::XErrc::host_allocation_failed && host::calls == 1 && frame == prefix,
             "failed string allocation retained partial data");
    }
    for (const bool callback_on_draft : {false, true}) {
        for (const auto callback : {revise_owner_value, release_owner}) {
            for (const auto bytes : {80u, 8192u}) {
                auto original = make();
                auto external = make();
                external.plain_root().blob.resize(bytes);
                external.plain_root().blob[0] = 183;
                auto a = xo::xassign(original.plain_root().blob, external.plain_root().blob);
                auto model = original.clone();
                model.plain_root().blob = external.plain_root().blob;
                const auto expected = model.save_compact(tight);
                auto queue = prefix;
                typed = callback_on_draft ? &original : &external;
                from = &typed->raw();
                {
                    Arm arm(callback);
                    auto got = save(original, queue, prefix.size(), tight, a);
                    need(got && *got == expected.size() && host::calls == 1, "compact string allocation callback");
                }
                need(queue == prefix + expected, "compact string read inputs after the output allocation callback");
            }
        }
    }

    // The destination object itself occupies bytes of the selected vector.
    // Both a registered arena and a separately allocated read-only view must
    // detect a nested overlap even though the vector head is elsewhere.
    auto object_in = [](std::uint8_t* raw, std::size_t bytes) {
        void* space = raw;
        auto* slot = std::align(alignof(std::string), sizeof(std::string), space, bytes);
        need(slot != nullptr, "no room for frame test object");
        return std::construct_at(static_cast<std::string*>(slot), "keep");
    };
    auto& block = donor.plain_root().blob;
    block.resize(256 + sizeof(std::string) + alignof(std::string));
    {
        auto* nested = object_in(block.data(), block.size());
        const auto before = donor.raw().copy_bytes();
        auto bad = save(draft, *nested, 2, tight, assignment);
        need(!bad && bad.code() == xo::XErrc::invalid_state && *nested == "keep" && donor.raw().copy_bytes() == before,
             "compact string output object inside a donor block");
        std::destroy_at(nested);
    }
    {
        // Only the retained character allocation overlaps the selected block.
        std::string external;
        void* chars = block.data();
        std::size_t room = block.size();
        host::arena_allocation = std::align(alignof(std::max_align_t), 128, chars, room);
        need(host::arena_allocation != nullptr, "no room for character allocation");
        host::arena_bytes = room;
        host::route_arena = true;
        external.reserve(64);
        need(external.data() == host::arena_allocation, "expected routed character allocation");
        const auto before = donor.raw().copy_bytes();
        auto bad = save(draft, external, 0, tight, assignment);
        need(!bad && bad.code() == xo::XErrc::invalid_state && external.empty() && donor.raw().copy_bytes() == before,
             "compact string output character capacity overlaps a donor block");
    }
    oracle.plain_root().blob.resize(block.size());
    auto wire = oracle.save_compact(tight);
    xo::XReceiver<xo::XLink::from_client> rx(xo::XUntypedBuffer::maximum_capacity(1u << 20));
    std::size_t block_offset;
    {
        auto v = rx.view<PathsRoot, xo::XCheck::bounds>(wire);
        need(bool(v), "view offset fixture");
        block_offset = reinterpret_cast<const char*>(v->root().blob.data()) - wire.data();
    }
    auto* nested = object_in(reinterpret_cast<std::uint8_t*>(wire.data() + block_offset), block.size());
    {
        auto v = rx.view<PathsRoot, xo::XCheck::bounds>(wire);
        need(bool(v), "view backed by ordinary string");
        const auto before = wire;
        auto bad = save(draft, *nested, 2, tight, xo::xassign(target, v->root().blob));
        need(!bad && bad.code() == xo::XErrc::invalid_state && *nested == "keep" && wire == before,
             "compact string output object inside a block read through a view");
    }
    std::destroy_at(nested);
}

// The free blocks and their directory travel as image bytes.
// save_verified_into and save_verified emit identical bytes.
xo::XWireHeader header_of(const std::string& wire) {
    need(wire.size()>=sizeof(xo::XWireHeader),"wire too small");
    xo::XWireHeader h{};std::memcpy(&h,wire.data(),sizeof(h));return h;
}
void hole_table_paths() {
    auto source=make();
    source.plain_root().name.reserve(64); // retires the 16-byte "verified paths" block
    const auto blocks=source.raw().free_block_count();const auto hole_bytes=source.raw().free_block_bytes();
    need(blocks!=0&&hole_bytes!=0,"free block fixture has no free block");
    std::string into;source.save_verified_into(into);
    const auto saved=source.save_verified();
    const auto h=header_of(into);
    need(into==saved,"save_verified_into differs from save_verified with holes");
    // A reused output that holds the dense size takes the one-pass path.
    source.save_verified_into(into);need(into==saved,"one-pass save differs with holes");
    need(h.extent_count==0&&h.free_dir!=0&&h.free_bytes==hole_bytes&&into.size()==h.used_bytes,
         "dense wire layout differs");
    auto loaded=xo::XUntypedBuffer::load_verified<PathsRoot>(into);check(loaded.root<PathsRoot>());
    need(loaded.free_block_count()==blocks&&loaded.free_block_bytes()==hole_bytes,"loaded free blocks differ");
    // An 8 KiB free block and 16 KiB of slack: zero-run elision skips both,
    // free-run emission skips only the free block's body, dense emission
    // skips nothing, and the default (automatic) emission sends the compact
    // wire.
    auto large=make();large.plain_root().blob.resize(8192);
    for(std::size_t i=0;i<80;++i)large.plain_root().blob[i]=std::uint8_t(i+1);
    large.plain_root().labels.reserve(8); // keeps the blob block off the arena tail
    large.plain_root().blob.reserve(16384); // relocates: the old 8 KiB block is retired
    const xo::XSaveOptions elide{.emission=xo::XWireEmission::zero_runs};
    const xo::XSaveOptions free_runs{.emission=xo::XWireEmission::free_runs};
    const auto runs=large.save_verified(free_runs);
    const auto dense_saved=large.save_verified(xo::XSaveOptions{.emission=xo::XWireEmission::dense});
    need(header_of(dense_saved).extent_count==0,"dense emission is not dense");
    // The 8 KiB block, less the free directory at its end; the emission
    // sends the block's link word.
    std::uint32_t freed=0;large.raw().for_each_free_block([&](xo::XBufferCore::WireHole h){freed=std::max(freed,h.bytes);});
    need(freed+large.raw().free_directory().bytes>=8192&&header_of(runs).extent_count==2&&
         runs.size()==dense_saved.size()-(freed-8)+16,
         "free-run emission did not skip the 8 KiB free block's body");
    std::string runs_into;large.save_verified_into(runs_into,free_runs);
    need(runs_into==runs,"save_verified_into differs from save_verified for free-run emission");
    large.save_verified_into(runs_into,free_runs);need(runs_into==runs,"reused output differs when free runs are skipped");
    const auto compact=large.save_compact();
    need(large.save_verified()==compact,"the default emission of a churned image is not its compact wire");
    std::string auto_into;large.save_verified_into(auto_into);
    need(auto_into==compact,"save_verified_into differs from save_verified for the default emission");
    large.save_verified_into(auto_into);need(auto_into==compact,"reused output differs for the default emission");
    const auto sparse=large.save_verified(elide);const auto sh=header_of(sparse);
    std::string sparse_into;large.save_verified_into(sparse_into,elide);
    need(sparse_into==sparse,"save_verified_into differs from save_verified for a sparse wire");
    large.save_verified_into(sparse_into,elide);need(sparse_into==sparse,"one-pass save differs for a sparse wire");
    auto from_sparse=xo::XUntypedBuffer::load_verified<PathsRoot>(sparse);check(from_sparse.root<PathsRoot>());
    const auto dh=header_of(dense_saved);
    need(dh.used_bytes==sh.used_bytes&&dh.free_dir==sh.free_dir&&dh.free_bytes==sh.free_bytes,
         "dense and sparse saves describe different images");
    need(sh.extent_count!=0&&sparse.size()+8192<dense_saved.size(),"elided save did not skip its zero runs (sparse wire)");
    auto from_dense=xo::XUntypedBuffer::load_verified<PathsRoot>(dense_saved);check(from_dense.root<PathsRoot>());
    need(from_dense.root<PathsRoot>().blob.size()==8192,"dense reload differs");
}

void zero_values_change_during_reserve() {
    auto source = make();
    typed = &source;
    auto& blob = source.plain_root().blob;
    blob.resize(65536);
    std::fill(blob.begin(), blob.end(), 0);
    const xo::XSaveOptions options{.emission = xo::XWireEmission::zero_runs};
    const auto before = source.save_verified(options);
    std::string out = "previous";
    {
        Arm arm([] {
            auto& bytes = typed->plain_root().blob;
            std::fill(bytes.begin(), bytes.end(), std::uint8_t{7});
        });
        auto result = source.try_save_verified_into(out, options);
        need(result && host::calls == 1, "zero-run reserve did not observe the changed values");
    }
    need(out.size() > before.size() && out == source.save_verified(options),
         "zero-run retry lost data after scalar edits");
    auto prior = xo::XBuffer<PathsRoot>::load(before);
    need(prior.plain_root().blob.back() == 0, "retained sparse snapshot changed");
    typed = nullptr;
}

// A zero-run save whose output must be reserved: a failed reservation
// leaves the previous output as it was (the try_ forms report the failure,
// the throwing forms throw std::bad_alloc); a sampled reservation that
// fails is retried once at the exact size when that is smaller; a source
// that changes shape while the output is reserved is refused with the
// entry point the caller used.
void zero_reserve_failures() {
    const xo::XSaveOptions elide{.emission = xo::XWireEmission::zero_runs};
    auto dense_values = make();
    auto& blob = dense_values.plain_root().blob;
    blob.resize(65536);
    for (std::size_t i = 0; i < blob.size(); ++i) blob[i] = std::uint8_t(i % 251 + 1);
    const auto expected = dense_values.save_verified(elide);
    need(header_of(expected).extent_count == 0, "dense-values fixture has a zero run");
    for (const std::size_t previous : {std::size_t(0), std::size_t(64)}) {
        // Below the header the reservation is sampled; from the header on
        // the previous output is examined first and then outgrown.
        const std::string original = previous ? std::string(previous, 'p') : std::string("previous");
        std::string out = original;
        {
            Arm arm;
            auto status = dense_values.try_save_verified_into(out, elide);
            need(!status && status.code() == xo::XErrc::host_allocation_failed && host::calls == 1,
                 "failed zero-run reservation not reported");
        }
        need(out == original, "failed zero-run reservation changed the previous output");
        bool thrown = false;
        {
            Arm arm;
            try { dense_values.save_verified_into(out, elide); } catch (const std::bad_alloc&) { thrown = true; }
        }
        need(thrown && out == original, "failed zero-run reservation did not throw or changed the output");
        dense_values.save_verified_into(out, elide);
        need(out == expected, "zero-run save after a failed reservation differs");
    }
    bool thrown = false;
    {
        Arm arm;
        try { (void)dense_values.save_verified(elide); } catch (const std::bad_alloc&) { thrown = true; }
    }
    need(thrown, "failed zero-run reservation of save_verified did not throw");

    auto sparse = make();
    sparse.plain_root().blob.resize(65536);
    const auto sparse_expected = sparse.save_verified(elide);
    need(header_of(sparse_expected).extent_count != 0, "sparse fixture has no zero run");
    std::string out = "previous";
    {
        Arm arm;
        auto status = sparse.try_save_verified_into(out, elide);
        need(status && host::calls == 1, "sampled zero-run reservation not retried at the exact size");
    }
    need(out == sparse_expected, "zero-run save after the exact-size retry differs");

    typed = &sparse;
    std::string fresh = "previous";
    {
        Arm arm(grow_payload);
        auto status = sparse.try_save_verified_into(fresh, elide);
        need(!status && status.code() == xo::XErrc::invalid_state &&
             status.error().message.rfind("save_verified_into: ", 0) == 0 && fresh == "previous",
             "zero-run source change not refused by save_verified_into");
    }
    auto again = make();
    again.plain_root().blob.resize(65536);
    typed = &again;
    bool refused = false;
    {
        Arm arm(grow_payload);
        try { (void)again.save_verified(elide); } catch (const xo::XException& e) {
            refused = e.code() == xo::XErrc::invalid_state && std::string_view(e.what()).starts_with("save_verified<T>(): ");
        }
    }
    need(refused, "zero-run source change not refused by save_verified");
    typed = nullptr;
}

// The first zero-run save after the free table was lost rebuilds it (in
// the header check, before any image byte is read): every entry point
// writes the wire a later save writes, also when the table is lost again
// while the output is reserved.
void zero_first_save_rebuilds() {
    const xo::XSaveOptions elide{.emission = xo::XWireEmission::zero_runs};
    auto prepare = [] {
        auto source = make();
        auto& r = source.plain_root();
        r.blob.resize(65536);
        r.labels.reserve(8);
        r.name.reserve(64); // retires the 16-byte "verified paths" block
        return source;
    };
    for (unsigned entry = 0; entry < 4; ++entry) {
        for (const bool lose_while_reserving : {false, true}) {
            auto source = prepare();
            typed = &source;
            source.raw().inband_lose();
            // Lost again while reserving: the table is rebuilt once first, so
            // the second rebuild finds the free state the reservation saw.
            if (lose_while_reserving) (void)source.save_verified(elide);
            need(lose_while_reserving == source.raw().free_table_complete(), "free table fixture not lost");
            std::string first = "previous";
            auto save = [&] {
                switch (entry) {
                case 0: first = source.save_verified(elide); break;
                case 1: { auto r = source.try_save_verified(elide); need(bool(r), "try_save_verified failed"); first = *r; break; }
                case 2: source.save_verified_into(first, elide); break;
                default: need(bool(source.try_save_verified_into(first, elide)), "try_save_verified_into failed");
                }
            };
            if (lose_while_reserving) {
                Arm arm([] { typed->raw().inband_lose(); });
                save();
                need(host::calls == 1, "zero-run reservation callback not exercised");
            } else {
                save();
            }
            need(source.raw().free_table_complete(), "zero-run save did not rebuild the free table");
            const auto h = header_of(first);
            need(h.extent_count != 0 && h.free_bytes != 0, "fixture wire has no zero run or free block");
            need(first == source.save_verified(elide), "zero-run save with a rebuild differs from a later save");
            auto loaded = xo::XUntypedBuffer::load_verified<PathsRoot>(first);
            check(loaded.root<PathsRoot>());
            need(loaded.free_block_bytes() == h.free_bytes, "rebuilt free blocks differ after the load");
            typed = nullptr;
        }
    }
    // A table lost after the wire is written (while the staged output is
    // shrunk, the reservation's second allocation) is not examined again:
    // the save keeps the wire of the image it read.
    for (unsigned entry = 0; entry < 4; ++entry) {
        auto source = prepare();
        typed = &source;
        const auto expected = source.save_verified(elide);
        need(source.raw().free_table_complete() && header_of(expected).extent_count != 0, "shrink fixture differs");
        std::string out = "previous";
        {
            Arm arm([] { typed->raw().inband_lose(); });
            host::remaining = 1;
            switch (entry) {
            case 0: out = source.save_verified(elide); break;
            case 1: { auto r = source.try_save_verified(elide); need(bool(r), "try_save_verified refused"); out = *r; break; }
            case 2: source.save_verified_into(out, elide); break;
            default: need(bool(source.try_save_verified_into(out, elide)), "try_save_verified_into refused");
            }
            need(host::calls == 1, "staged output shrink not exercised");
        }
        need(out == expected && !source.raw().free_table_complete(), "zero-run save examined the source after writing");
        typed = nullptr;
    }
}

// A zero-run save reports what the dense save of the same entry point
// reports when there is no root of the requested type: a buffer of untyped
// blocks, an unverified load and a buffer emptied by a failed reload are
// refused with the same code and message.
template<class T> std::string refusal(xo::XUntypedBuffer& b, unsigned entry, xo::XWireEmission emission) {
    const xo::XSaveOptions options{.emission = emission};
    auto text = [](const xo::XError& e) { return std::string(xo::to_string(e.code)) + ": " + e.message; };
    std::string out = "previous";
    try {
        switch (entry) {
        case 0: (void)b.save_verified<T>(options); return "saved";
        case 1: { auto r = b.try_save_verified<T>(options); return r ? "saved" : text(r.error()); }
        case 2: b.save_verified_into<T>(out, options); return "saved";
        default: { auto s = b.try_save_verified_into<T>(out, options); return s ? "saved" : text(s.error()); }
        }
    } catch (const xo::XException& e) {
        return std::string(xo::to_string(e.code())) + ": " + e.what();
    }
}
void zero_no_root_matches_dense() {
    const auto cap = xo::XUntypedBuffer::maximum_capacity(1024 * 1024).with_growth(xo::XGrowPolicy::Automatic);
    auto large = make();
    large.plain_root().blob.resize(65536);
    const auto wire = large.save_verified();
    auto blocks = [&] {
        xo::XUntypedBuffer b(65536, cap);
        (void)b.arena()->allocate_aligned(5000, 8);
        need(b.arena()->used_end >= 4096, "untyped-blocks fixture below the zero-run scan size");
        return b;
    };
    auto unverified = [&] { return xo::XUntypedBuffer::load_unverified(wire, cap); };
    auto emptied = [&] {
        auto b = xo::XUntypedBuffer::load_verified<PathsRoot>(wire, cap);
        need(!b.try_reload_verified<PathsRoot>(std::string("bad")), "failed-reload fixture loaded");
        return b;
    };
    for (unsigned entry = 0; entry < 4; ++entry) {
        auto a = blocks(), b = blocks();
        const auto dense = refusal<WideRoot>(a, entry, xo::XWireEmission::dense);
        need(dense != "saved" && refusal<WideRoot>(b, entry, xo::XWireEmission::zero_runs) == dense,
             "zero-run save without a root differs from the dense save (untyped blocks)");
        auto c = unverified(), d = unverified();
        const auto dense_unverified = refusal<PathsRoot>(c, entry, xo::XWireEmission::dense);
        need(dense_unverified != "saved" &&
             refusal<PathsRoot>(d, entry, xo::XWireEmission::zero_runs) == dense_unverified,
             "zero-run save without a root differs from the dense save (unverified load)");
        auto e = emptied(), f = emptied();
        const auto dense_emptied = refusal<PathsRoot>(e, entry, xo::XWireEmission::dense);
        need(dense_emptied != "saved" && refusal<PathsRoot>(f, entry, xo::XWireEmission::zero_runs) == dense_emptied,
             "zero-run save without a root differs from the dense save (failed reload)");
    }
    auto g = blocks();
    need(refusal<WideRoot>(g, 0, xo::XWireEmission::zero_runs).rfind("no_root: save_verified<T>(): ", 0) == 0,
         "zero-run save_verified without a root does not report no_root for save_verified");
}

}

int main(int argc,char** argv) {try {
    if(argc==3 && std::string_view(argv[1])=="--write-wire") {
        auto source=make();
        const auto wire=source.save_verified();
        std::ofstream f(argv[2],std::ios::binary);f.write(wire.data(),wire.size());need(bool(f),"wire write failed");return 0;
    }
    if(argc==3 && std::string_view(argv[1])=="--read-wire") {
        std::ifstream f(argv[2],std::ios::binary);std::string wire((std::istreambuf_iterator<char>(f)),{});
        need(bool(f)||f.eof(),"wire read failed");auto source=xo::XUntypedBuffer::load_verified<PathsRoot>(wire);
        check(source.root<PathsRoot>());return 0;
    }
    into_exact_hot_and_oom();into_owner_callbacks();into_alias_and_unverified();
    hole_table_paths();
    zero_values_change_during_reserve();zero_reserve_failures();zero_first_save_rebuilds();zero_no_root_matches_dense();
    // The composing string form checks its inputs and reads them before it
    // grows its output only with XBUFFER_SAVE_SELF_CHECK (XBUFFER_HARDENED).
    if constexpr (xo::detail::save_self_check) compact_string_storage(false);
    compact_string_storage(true);
    std::cout<<"verified paths: four groups, exact/hot/OOM/owner callbacks/alias/V2 hole table/zero-run reservation/compact strings and frames passed\n";
    return 0;
}catch(const std::exception& e){host::remaining=-1;host::callback=nullptr;std::cerr<<e.what()<<'\n';return 1;}}
