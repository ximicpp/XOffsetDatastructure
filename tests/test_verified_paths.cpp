#include "xoffsetdatastructure.hpp"
#include "xoffset_receiver.hpp"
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
// over-aligned object (XBuffer is 64-byte aligned, so is any control block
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

namespace xo = XOffsetDatastructure;
struct PathsRoot {
    std::uint64_t value{};
    bool enabled{};
    xo::XString name;
    xo::XVector<std::uint8_t> blob;
    xo::XVector<xo::XString> labels;
};
XOFFSET_RECORD_DERIVED(PathsRoot, (), value, enabled, name, blob, labels)
XOFFSET_REGISTER_SCHEMA_NAME(PathsRoot, "test.VerifiedPathsRoot")

namespace {
void need(bool b, const char* m) { if (!b) throw std::runtime_error(m); }
auto make() {
    auto result = xo::TypedXBuffer<PathsRoot>::create(32768,
        xo::XBuffer::maximum_capacity(1024 * 1024).with_growth(xo::XGrowPolicy::Automatic));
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
xo::TypedXBuffer<PathsRoot>* typed{};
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
    auto source=make();auto* base=source.get_address();auto epoch=source.epoch();auto handle=source.handle();
    auto* root=&source.plain_root();const auto raw=source.copy_bytes();const auto logical=source.get_size();
    std::string out="original destination value";
    bool oom=false;
    {Arm arm;try{source.save_verified_into(out);}catch(const std::bad_alloc&){oom=true;}}
    need(oom && out=="original destination value" && source.copy_bytes()==raw && source.get_size()==logical,
         "new API output OOM changed value or source");
    source.save_verified_into(out);
    need(out==source.save_verified() && source.get_address()==base && source.epoch()==epoch && handle.get()==root,
         "into differs from exact save_verified V2 bytes or moved owner");
    // Verified saves cut the wire at used_end and leave the logical length.
    need(source.get_size()==logical,"save_verified_into changed the logical length");
    const auto capacity=out.capacity();
    {Arm arm;source.save_verified_into(out);need(host::remaining==0,"hot output capacity allocated");}
    need(out.capacity()==capacity,"hot capacity changed");
    auto loaded=xo::XBuffer::load_verified<PathsRoot>(out);check(loaded.root<PathsRoot>());
    // The owning save_verified leaves the logical length too, on output OOM
    // and after a successful save.
    auto old=make();const auto old_logical=old.get_size();
    need(old_logical>old.arena()->used_end,"OOM fixture lacks spare extent");
    {Arm arm;bool failed=false;try{(void)old.save_verified();}catch(const std::bad_alloc&){failed=true;}
        need(failed && old.get_size()==old_logical,"save_verified output OOM changed the logical length");}
    need(old.save_verified()==out && old.get_size()==old_logical,"save_verified changed the logical length");
}

void into_owner_callbacks() {
    for(unsigned action=0;action<5;++action) {
        auto source=make();xo::XBufferCore destination;auto other=make();
        from=&source;typed=&source;to=action==1?static_cast<xo::XBufferCore*>(&other):&destination;
        const auto base=source.get_address();const auto epoch=source.epoch();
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
            auto loaded=xo::XBuffer::load_verified<PathsRoot>(out);check(loaded.root<PathsRoot>());
        }
        if(action==0 || action==1) need(to->get_address()==base,"record did not follow actual moved payload");
        if(action==3) need(source.epoch()==epoch && source.get_address()==base,"in-place callback changed identity unexpectedly");
    }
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
    auto prior = xo::TypedXBuffer<PathsRoot>::load(before);
    need(prior.plain_root().blob.back() == 0, "retained sparse snapshot changed");
    typed = nullptr;
}

void into_alias_and_unverified() {
    auto source=make();
    auto* raw=source.arena()->allocate_aligned(sizeof(std::string),alignof(std::string));
    auto* alias=std::construct_at(static_cast<std::string*>(raw),"alias");
    rejects([&]{source.save_verified_into(*alias);});need(*alias=="alias","alias rejected after output mutation");
    std::destroy_at(alias);
    {
        // A legal replaceable operator-new route gives string an allocation
        // inside this arena while the string object itself remains external.
        // clear() retains capacity, so testing only size() would miss it.
        std::string external;
        host::arena_allocation=source.arena()->allocate_aligned(2048,alignof(std::max_align_t));
        host::arena_bytes=2048;host::route_arena=true;external.reserve(1024);
        need(external.data()==host::arena_allocation,"custom arena string allocation not used");
        external.clear();need(external.empty() && external.capacity()>=1024,"empty retained-capacity fixture differs");
        const auto before=source.copy_bytes();
        rejects([&]{source.save_verified_into(external);});
        need(external.empty() && source.copy_bytes()==before,"capacity-only alias changed source/output");
    }
    auto unverified=xo::XBuffer::load_unverified(source.bytes());std::string out="keep";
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
    // Assignment can retain the preceding frame's large capacity on libstdc++.
    std::string cold_frame = prefix + "stale";
    need(cold_frame.capacity() < prefix.size() + want.size(), "cold output already fits the wire");
    const auto bad_save = [&] {
        Arm arm;
        return save(draft, cold_frame, prefix.size(), tight, assignment);
    }();
    need(!bad_save && bad_save.code() == xo::XErrc::host_allocation_failed &&
         host::calls == 1 && cold_frame == prefix, "failed string allocation retained partial data");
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
                from = typed;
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
        const auto before = donor.copy_bytes();
        auto bad = save(draft, *nested, 2, tight, assignment);
        need(!bad && bad.code() == xo::XErrc::invalid_state && *nested == "keep" && donor.copy_bytes() == before,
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
        const auto before = donor.copy_bytes();
        auto bad = save(draft, external, 0, tight, assignment);
        need(!bad && bad.code() == xo::XErrc::invalid_state && external.empty() && donor.copy_bytes() == before,
             "compact string output character capacity overlaps a donor block");
    }
    oracle.plain_root().blob.resize(block.size());
    auto wire = oracle.save_compact(tight);
    xo::XReceiver<xo::XLink::from_client> rx(xo::XBuffer::maximum_capacity(1u << 20));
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
    const auto blocks=source.free_block_count();const auto hole_bytes=source.free_block_bytes();
    need(blocks!=0&&hole_bytes!=0,"free block fixture has no free block");
    std::string into;source.save_verified_into(into);
    const auto saved=source.save_verified();
    const auto h=header_of(into);
    need(into==saved,"save_verified_into differs from save_verified with holes");
    // A reused output that holds the dense size takes the one-pass path.
    source.save_verified_into(into);need(into==saved,"one-pass save differs with holes");
    need(h.extent_count==0&&h.free_dir!=0&&h.free_bytes==hole_bytes&&into.size()==h.used_bytes,
         "dense wire layout differs");
    auto loaded=xo::XBuffer::load_verified<PathsRoot>(into);check(loaded.root<PathsRoot>());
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
    std::uint32_t freed=0;large.for_each_free_block([&](xo::XBufferCore::WireHole h){freed=std::max(freed,h.bytes);});
    need(freed+large.free_directory().bytes>=8192&&header_of(runs).extent_count==2&&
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
    auto from_sparse=xo::XBuffer::load_verified<PathsRoot>(sparse);check(from_sparse.root<PathsRoot>());
    const auto dh=header_of(dense_saved);
    need(dh.used_bytes==sh.used_bytes&&dh.free_dir==sh.free_dir&&dh.free_bytes==sh.free_bytes,
         "dense and sparse saves describe different images");
    need(sh.extent_count!=0&&sparse.size()+8192<dense_saved.size(),"elided save did not skip its zero runs (sparse wire)");
    auto from_dense=xo::XBuffer::load_verified<PathsRoot>(dense_saved);check(from_dense.root<PathsRoot>());
    need(from_dense.root<PathsRoot>().blob.size()==8192,"dense reload differs");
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
        need(bool(f)||f.eof(),"wire read failed");auto source=xo::XBuffer::load_verified<PathsRoot>(wire);
        check(source.root<PathsRoot>());return 0;
    }
    into_exact_hot_and_oom();into_owner_callbacks();zero_values_change_during_reserve();into_alias_and_unverified();
    hole_table_paths();
    compact_string_storage(false);
    compact_string_storage(true);
    std::cout<<"verified paths: hot/OOM/owner callbacks/alias/V2 hole table/compact strings and frames passed\n";
    return 0;
}catch(const std::exception& e){host::remaining=-1;host::callback=nullptr;std::cerr<<e.what()<<'\n';return 1;}}
