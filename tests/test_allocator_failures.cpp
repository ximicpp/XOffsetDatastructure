#include <algorithm>
// Real global-new failures, armed only around the allocator operation under test.
#include <array>
#include <cstdlib>
#include <new>
#include <iostream>
#include <cstring>
#include "allocator_model_support.hpp"
#include "../xoffsetdatastructure.hpp"
using namespace XOffsetDatastructure;
using allocator_model::require;
namespace { thread_local long fail_after=-1; thread_local bool watch=false; thread_local std::size_t attempts=0,hits=0; }
void* operator new(std::size_t n) {
    if(watch) { ++attempts; if(fail_after==0) {fail_after=-1;++hits;throw std::bad_alloc();} if(fail_after>0)--fail_after; }
    if(auto* p=std::malloc(n?n:1))return p; throw std::bad_alloc();
}
void* operator new[](std::size_t n) {return ::operator new(n);}
void operator delete(void* p) noexcept {std::free(p);}
void operator delete[](void* p) noexcept {std::free(p);}
void operator delete(void* p,std::size_t) noexcept {std::free(p);}
void operator delete[](void* p,std::size_t) noexcept {std::free(p);}
struct AllocatorFailureRoot {XVector<std::uint32_t> values;};
XOFFSET_RECORD_DERIVED(AllocatorFailureRoot, (), values)
XOFFSET_REGISTER_SCHEMA_NAME(AllocatorFailureRoot,"test.AllocatorFailureRoot")
namespace {
using Holes=std::vector<XBufferCore::WireHole>;
Holes holes_of(const XBufferCore& b) { Holes out; b.for_each_free_block([&](XBufferCore::WireHole h){out.push_back(h);}); return out; }
bool same(const Holes& a,const Holes& c) {
    if(a.size()!=c.size()) return false;
    for(std::size_t i=0;i<a.size();++i) if(a[i].offset!=c[i].offset||a[i].bytes!=c[i].bytes) return false;
    return true;
}
}
// The allocator keeps its state in the payload: no allocation, retirement (of
// any size, the free directory's growth included), save or verified load of
// the free blocks makes a host allocation, so there is no failure point to
// arm, and every entry is kept.
void inband_makes_no_host_allocation() {
    auto b=XBuffer::create<AllocatorFailureRoot>(4*1024*1024,XBuffer::maximum_capacity(4*1024*1024));
    std::vector<void*> blocks; blocks.reserve(4096);
    attempts=hits=0;fail_after=0;watch=true;
    for(unsigned i=0;i<4096;++i) blocks.push_back(b.arena()->allocate_aligned(8+8*(i%61)+(i%97==0?8192:0),8));
    for(unsigned i=0;i<4096;i+=2) b.arena()->deallocate(blocks[i],8+8*(i%61)+(i%97==0?8192:0));
    for(unsigned i=0;i<2048;++i) blocks[2*i]=b.arena()->allocate_aligned(8+8*(i%37),8);
    for(unsigned i=0;i<4096;++i) b.arena()->deallocate(blocks[i],i%2 ? 8+8*(i%61)+(i%97==0?8192:0) : 8+8*((i/2)%37));
    watch=false;fail_after=-1;
    require(attempts==0 && hits==0,"an in-band allocator operation made a host allocation");
    require(b.free_table_complete() && b.free_block_count()!=0,"in-band retirements lost an entry");
    // Free-run emission carries the image itself; the automatic default would
    // send this churned buffer as compact wire, which has no free blocks.
    const XSaveOptions image{.emission=XWireEmission::free_runs};
    const auto frame=b.save_verified<AllocatorFailureRoot>(image);
    auto loaded=XBuffer::load_verified<AllocatorFailureRoot>(frame);
    require(same(holes_of(loaded),holes_of(b)) && loaded.save_verified<AllocatorFailureRoot>(image)==frame,
            "in-band free blocks did not travel with the payload");
}

void owning_save_oom_and_retry() {
    struct Fixture { std::size_t elements; std::size_t boundary_wire_bytes; };
    constexpr std::array fixtures{
        Fixture{80, 0}, Fixture{114, 512}, Fixture{116, 520}, Fixture{1u << 18, 0}
    };
    for (const auto [size, boundary_wire_bytes] : fixtures) {
        auto source = TypedXBuffer<AllocatorFailureRoot>::create(
            32768, XBuffer::maximum_capacity(2u << 20).with_growth(XGrowPolicy::Automatic));
        source.plain_root().values.resize(size, std::uint32_t(23));
        const auto raw = source.copy_bytes();
        const auto logical = source.get_size();
        const auto* address = source.get_address();
        const auto epoch = source.epoch();

        attempts = hits = 0;
        fail_after = 0;
        watch = true;
        bool failed = false;
        try {
            (void)source.save_verified();
        } catch (const std::bad_alloc&) {
            failed = true;
        }
        watch = false;
        fail_after = -1;
        require(failed && hits == 1, "owning save did not report output allocation failure");
        require(source.copy_bytes() == raw && source.get_size() == logical &&
                source.get_address() == address && source.epoch() == epoch,
                "owning save allocation failure changed the source");

        const auto owned = source.save_verified();
        if (boundary_wire_bytes != 0)
            require(owned.size() == boundary_wire_bytes, "fixture does not straddle the staged-copy limit");
        std::string into;
        source.save_verified_into(into);
        require(owned == into, "retry differs from reusable output");
        source.plain_root().values[0] = 91;
        auto loaded = TypedXBuffer<AllocatorFailureRoot>::load(owned);
        const auto& values = loaded.plain_root().values;
        require(values.size() == size && values.front() == 23 && values.back() == 23,
                "retry did not return an independently owned snapshot");
    }
}

int main() {try {
    inband_makes_no_host_allocation();
    owning_save_oom_and_retry();
    std::cout<<"{\"status\":\"passed\",\"in_band\":true}\n";
    return 0;
} catch(const std::exception& e) {watch=false;std::cerr<<e.what()<<'\n';return 1;} }
