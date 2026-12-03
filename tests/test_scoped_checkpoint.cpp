// Scoped checkpoints (experimental): XSaveOptions::scoped_checkpoint,
// XDeltaOptions::scoped_checkpoint, try_checkpoint and try_checkpoint_into.
// With pin quarantine (XBUFFER_PIN_QUARANTINE, set by XBUFFER_HARDENED) a block
// retired inside a pin scope is held until the scope closes, and the ordinary
// image, delta and clone entries refuse there. A checkpoint is allowed: it is
// the buffer as the scope will leave it (the held blocks free in it), while
// the buffer keeps the held blocks untouched. Checked here:
//  - a checkpoint inside a scope equals the save of a twin buffer that made
//    the same edits and closed its scope, in every emission, written directly
//    into a reused output or saved from a settled copy (fixed directory
//    shapes, and random edit sequences: XBUFFER_CHECKPOINT_SEEDS seeds, 400 by
//    default); a full-tier receiver loads it and a free directory in it has
//    at least two entries;
//  - deltas taken in a scope (copy and touches baselines, string and span
//    forms) reconstruct the checkpoint on a full-tier receiver;
//  - replacing the content inside a scope drops the old content's held blocks;
//  - failures are returned: no room for the free directory, an owner record
//    that cannot be registered, a held block that could not be listed (the
//    next image recovers it).
// In other builds the same calls behave as try_clone and the ordinary saves.
// Built as test_scoped_checkpoint, _hardened, _noexc and _hardened_noexc.
#include "xbuffer.hpp"
#include "xbuffer_receiver.hpp"
#include <array>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <new>
#include <random>
#include <span>
#include <string>
#include <vector>
using namespace xbuffer;

struct CheckpointTown {
    std::uint64_t tick{};
    XVector<std::uint32_t> inventory;
    XString name;
};
XBUFFER_RECORD(CheckpointTown, tick, inventory, name)
XBUFFER_REGISTER_SCHEMA_NAME(CheckpointTown, "test.scoped_checkpoint.Town")

struct CheckpointCoin {
    std::uint64_t value{};
};
XBUFFER_RECORD(CheckpointCoin, value)
XBUFFER_REGISTER_SCHEMA_NAME(CheckpointCoin, "test.scoped_checkpoint.Coin")

struct CheckpointBag {
    std::uint64_t tick{};
    XVector<std::uint64_t> wide;
    XVector<std::uint32_t> narrow;
    XString note;
    XVector<XString> names;
};
XBUFFER_RECORD(CheckpointBag, tick, wide, narrow, note, names)
XBUFFER_REGISTER_SCHEMA_NAME(CheckpointBag, "test.scoped_checkpoint.Bag")

#if defined(__cpp_exceptions)
// Allocation failure on demand (the held-block list's growth, below).
namespace {
int fail_allocation_countdown = 0;
}
void* operator new(std::size_t n) {
    if (fail_allocation_countdown > 0 && --fail_allocation_countdown == 0) throw std::bad_alloc();
    if (void* p = std::malloc(n ? n : 1)) return p;
    throw std::bad_alloc();
}
void operator delete(void* p) noexcept { std::free(p); }
void operator delete(void* p, std::size_t) noexcept { std::free(p); }
#endif

namespace {
using Town = XBuffer<CheckpointTown>;
using Coin = XBuffer<CheckpointCoin>;
using Bag = XBuffer<CheckpointBag>;
constexpr XSaveOptions dense{.emission = XWireEmission::dense, .scoped_checkpoint = true};
constexpr XDeltaOptions checkpoint_delta{.scoped_checkpoint = true};
constexpr std::array modes{XWireEmission::dense, XWireEmission::automatic, XWireEmission::free_runs,
                           XWireEmission::zero_runs};

void require(bool ok, const char* what) {
    if (!ok) {
        std::fprintf(stderr, "scoped checkpoint: %s\n", what);
        std::exit(1);
    }
}

MaximumCapacity limit() { return XUntypedBuffer::maximum_capacity(1u << 20); }

std::uint32_t word_at(const std::string& wire, std::size_t at) {
    std::uint32_t v = 0;
    if (at + 4 <= wire.size()) std::memcpy(&v, wire.data() + at, 4);
    return v;
}

// A dense image's free directory (header word at 32) has at least two
// entries and lies inside the image.
void require_directory(const std::string& wire) {
    const std::uint32_t dir = word_at(wire, 32);
    if (dir == 0) return;
    const std::uint32_t cap = word_at(wire, dir + 4);
    require(cap >= 2 && std::uint64_t(dir) + 8u + 8u * std::uint64_t(cap) <= wire.size(),
            "free directory of at least two entries inside the image");
}

// ---- A checkpoint during an edit: saves, clones and deltas ----------------

Town initial() {
    auto town = Town::create(8192, limit());
    require(town.edit([](CheckpointTown& r) {
        r.tick = 1;
        r.inventory.reserve(32);
        for (unsigned i = 0; i != 32; ++i) r.inventory.push_back(200 + i);
        r.name = "town with a building behind the inventory block";
    }), "initial edit");
    return town;
}

void grow(CheckpointTown& r) {
    r.tick = 2;
    r.inventory.reserve(160);
    r.inventory.push_back(932);
}

struct Stream {
    XDeltaBaseline base;
    Town replica = Town::create(8192, limit());
    XDeltaCursor cursor{};
    XReceiver<XLink::from_client> rx{limit()};

    void apply(const std::string& delta, const std::string& expected) {
        require(!delta.empty(), "a checkpoint delta was written");
        require(bool(rx.apply_delta<XCheck::full>(replica, delta, cursor)), "full receiver applies checkpoint delta");
        require(replica.save_verified({.emission = XWireEmission::dense}) == expected,
                "delta reconstructs exact checkpoint");
    }

    void send(Town& live, const std::string& expected) { apply(live.save_delta(base, checkpoint_delta), expected); }
};

void checkpoint_during_edit() {
    auto reference = initial();
    auto live = initial();
    Stream copy{XDeltaBaseline(XDeltaRecord::copy, 1901)};
    Stream touches{XDeltaBaseline(XDeltaRecord::touches, 1902)};
    const auto first = reference.save_verified(dense);
    copy.send(live, first);
    touches.send(live, first);
    require(reference.edit(grow), "reference edit");
    const auto second = reference.save_verified(dense);
    auto reuse = Town::create(8192, limit());
    auto other_size = Town::create(4096, limit());
    const void* const mapping = reuse.raw().get_address();
    require(live.edit([&](CheckpointTown& r) {
        const auto* old = r.inventory.data();
        grow(r);
        live.touch(r);
        require(old != r.inventory.data(), "inventory did retire its old block");
        if constexpr (detail::pin_quarantine) {
            auto refused = live.try_save_verified({.emission = XWireEmission::dense});
            require(!refused && refused.code() == XErrc::borrowed, "an ordinary save stays refused in the scope");
        }
        for (auto mode : modes) {
            const XSaveOptions option{.emission = mode, .scoped_checkpoint = true};
            const auto expected = reference.save_verified({.emission = mode});
            std::string fresh;
            live.save_verified_into(fresh, option);
            require(fresh == expected && live.save_verified(option) == expected, "owning and fresh saves");
            fresh.reserve(16384);
            auto status = live.try_save_verified_into(fresh, option);
            auto own = live.try_save_verified(option);
            require(status && fresh == expected && own && *own == expected, "reused and result saves");
            require(bool(Town::try_load(fresh, limit())), "full receiver accepts saved checkpoint");
        }
        require_directory(live.save_verified(dense));
        require(live.save_compact() == reference.save_compact(), "compact graph");
        auto own = live.try_checkpoint();
        auto untyped = live.raw().try_checkpoint();
        require(own && untyped && untyped->save_verified<CheckpointTown>({.emission = XWireEmission::dense}) == second,
                "fresh checkpoints");
        require(bool(live.try_checkpoint_into(reuse)), "checkpoint into a reused mapping");
        require(bool(live.raw().try_checkpoint_into(other_size.raw())), "checkpoint into different-sized owner");
        if constexpr (detail::pin_quarantine) {
            auto ordinary = live.try_clone();
            require(!ordinary && ordinary.code() == XErrc::borrowed, "checkpoint leaves ordinary scope policy intact");
        }
        for (Town* image : {&*own, &reuse, &other_size}) {
            require(image->save_verified({.emission = XWireEmission::dense}) == second,
                    "clone has a complete and exact free directory");
            image->plain_root().tick = 999;
        }
        require(reuse.raw().get_address() == mapping && r.tick == 2, "clone independence and reused mapping");

        copy.send(live, second);
        std::array<char, 1> short_buffer{'q'};
        auto needed = live.try_save_delta_into(std::span<char>(short_buffer), touches.base, checkpoint_delta);
        require(needed && *needed > 1 && short_buffer[0] == 'q', "span sizes the queued checkpoint");
        r.tick = 3;
        live.touch(r.tick);
        std::string queued(*needed, '\0');
        require(live.save_delta_into(std::span<char>(queued), touches.base, checkpoint_delta) == queued.size(),
                "span retry");
        touches.apply(queued, second);
        reference.plain_root().tick = 3;
        const auto third = reference.save_verified(dense);
        live.read([&](const CheckpointTown&) {
            copy.send(live, third);
            touches.send(live, third);
            return 0;
        });
        if constexpr (detail::pin_quarantine)
            require(old[0] == 200 && old[31] == 231, "all snapshots leave the borrowed storage untouched");
    }), "captured edit");
    require(live.save_verified(dense) == reference.save_verified(dense), "outer pin settled as predicted");
    live.plain_root().tick = reference.plain_root().tick = 4;
    live.touch(live.plain_root().tick);
    const auto fourth = reference.save_verified(dense);
    copy.send(live, fourth);
    touches.send(live, fourth);
}

// ---- Replacing the content inside a scope ---------------------------------

void replace_content_during_edit() {
    auto incoming = initial();
    incoming.plain_root().inventory[0] = 751;
    const auto saved = incoming.save_verified(dense);
    XReceiver<XLink::from_client> rx(limit());
    for (unsigned op = 0; op != 5; ++op) {
        auto dst = initial();
        require(dst.edit([&](CheckpointTown& previous) {
            grow(previous);
            // The replacement ends this lineage. previous is not used again.
            if (op == 0) incoming.clone_into(dst);
            else if (op == 1) require(bool(incoming.try_clone_into(dst)), "replace by result clone");
            else if (op == 2) require(bool(rx.reload(dst, saved)), "replace by reload");
            else if (op == 3) require(bool(incoming.try_checkpoint_into(dst)), "replace by checkpoint");
            else (void)dst.reset();
        }), "replacement edit closed");
        const auto final_wire = dst.save_verified(dense);
        require(bool(Town::try_load(final_wire, limit())), "old held blocks did not retire replacement bytes");
        if (op == 4) require(dst.plain_root().inventory.empty(), "new root stayed empty");
        else require(final_wire == saved, "replacement bytes survived old scope exit");
    }
}

// ---- Fixed directory shapes ------------------------------------------------

// The reference retires its blocks outside any scope before saving; the live
// buffer retires the same blocks inside an edit and saves there. Equal wires
// also check the directory's placement, size order and the links between
// blocks of equal size.
void check_directory(const std::vector<unsigned>& existing, const std::vector<unsigned>& held) {
    auto live = Coin::create(131072, limit()), reference = Coin::create(131072, limit());
    auto prepare = [&](Coin& owner) {
        owner.plain_root().value = 73;
        auto alloc = owner.raw().allocator<std::uint64_t>();
        auto allocate = [&](const std::vector<unsigned>& sizes) {
            std::vector<std::uint64_t*> blocks;
            for (const auto size : sizes) {
                auto* ptr = alloc.allocate(size / 8);
                std::memset(ptr, 0x39, size);
                blocks.push_back(ptr);
            }
            return blocks;
        };
        const auto old = allocate(existing);
        auto blocks = allocate(held);
        for (std::size_t i = 0; i < old.size(); ++i) alloc.deallocate(old[i], existing[i] / 8);
        return blocks;
    };
    const auto live_blocks = prepare(live), reference_blocks = prepare(reference);
    auto reference_alloc = reference.raw().allocator<std::uint64_t>();
    for (std::size_t i = 0; i < held.size(); ++i) reference_alloc.deallocate(reference_blocks[i], held[i] / 8);
    std::string out;
    out.reserve(131072);
    const char* const mapping = out.data();
    require(live.edit([&](CheckpointCoin&) {
        auto alloc = live.raw().allocator<std::uint64_t>();
        for (std::size_t i = 0; i < held.size(); ++i) alloc.deallocate(live_blocks[i], held[i] / 8);
        for (auto mode : modes) {
            const XSaveOptions opt{.emission = mode, .scoped_checkpoint = true};
            out.clear();
            require(bool(live.try_save_verified_into(out, opt)), "save into cleared but reserved output");
            require(out == reference.save_verified({.emission = mode}) && out.data() == mapping,
                    "settled directory and output reuse");
            require(bool(Coin::try_load(out, limit())), "receiver accepted directory and block links");
            if (mode == XWireEmission::dense) require_directory(out);
        }
        if constexpr (detail::pin_quarantine)
            require(*reinterpret_cast<const unsigned char*>(live_blocks.front()) == 0x39, "retired bytes survived saves");
    }), "directory edit");
    require(live.save_verified(dense) == reference.save_verified(dense), "settled source after directory edits");
}

void reserved_directories() {
    check_directory({}, {8});                          // first directory appended at the end
    check_directory({}, {40});                         // directory takes all of the first held block
    check_directory({}, {48});                         // a hosted directory and a block before it
    check_directory({}, {256, 96, 192, 96, 128, 96});  // hosted directory, insertion and chaining
    check_directory({128, 96, 192}, {192, 96, 64, 96, 128});
    check_directory({72, 8, 16, 24, 32, 40, 48, 56}, {80, 88, 96, 104});  // directory grows (settled copy)
    std::vector<unsigned> classes;
    for (unsigned size = 8; size <= 248; size += 8) classes.push_back(size);
    check_directory(classes, {128, 48, 16, 224});
    check_directory({}, {8192, 16384, 8192});          // sparse emission (settled copy)
}

// A reserved output needs no second arena for a dense checkpoint.
void reserved_checkpoint_storage() {
    auto live = initial(), reference = initial();
    require(reference.edit(grow), "reference storage edit");
    const auto expected = reference.save_verified(dense);
    std::string out;
    out.reserve(32768);
    require(live.edit([&](CheckpointTown& root) {
        grow(root);
        detail::fail_next_vm_operation(detail::VmOperation::Reserve);
        auto status = live.try_save_verified_into(out, dense);
        detail::clear_vm_failures();
        require(status && out == expected, "reserved dense checkpoint needs no separate arena");
    }), "save with a reserved output");
}

// ---- Random edit sequences against a twin ----------------------------------

// One edit sequence, the same for the live buffer and its twin: container
// growth, strings, erasures and raw blocks of chosen sizes (all raw blocks
// are released by the end, so the image is the root's graph and its holes).
struct Edits {
    std::mt19937_64 rng;
    std::vector<std::pair<std::uint64_t*, unsigned>> raw;

    explicit Edits(std::uint64_t seed) : rng(seed) {}
    unsigned pick(unsigned n) { return static_cast<unsigned>(rng() % n); }
    unsigned raw_size() {
        const unsigned kind = pick(16);
        if (kind < 11) return 8u * (1u + pick(32));       // small classes
        if (kind < 15) return 8u * (33u + pick(480));     // up to 4 KiB
        return 8192u * (1u + pick(2));                   // large: sparse emissions
    }
    void run(Bag& bag, CheckpointBag& r, unsigned steps, bool release_raw) {
        auto alloc = bag.raw().allocator<std::uint64_t>();
        for (unsigned step = 0; step != steps; ++step) {
            switch (pick(9)) {
            case 0:
                if (r.wide.capacity() < 8192) r.wide.reserve(r.wide.capacity() * 2 + 1 + pick(40));
                break;
            case 1: for (unsigned i = pick(24); i != 0; --i) r.wide.push_back(rng()); break;
            case 2: for (unsigned i = pick(40); i != 0; --i) r.narrow.push_back(static_cast<std::uint32_t>(rng())); break;
            case 3: r.note = std::string(pick(300), static_cast<char>('a' + pick(26))); break;
            case 4: r.names.push_back(std::string(1 + pick(90), 'n')); break;
            case 5:
                if (!r.names.empty()) r.names.erase(r.names.begin() + pick(static_cast<unsigned>(r.names.size())));
                break;
            case 6:
            case 7: {
                const unsigned size = raw_size();
                auto* p = alloc.allocate(size / 8);
                std::memset(p, 0x5a, size);
                raw.emplace_back(p, size);
                break;
            }
            default:
                if (!raw.empty()) {
                    const unsigned i = pick(static_cast<unsigned>(raw.size()));
                    alloc.deallocate(raw[i].first, raw[i].second / 8);
                    raw.erase(raw.begin() + i);
                }
                break;
            }
            r.tick += 1;
        }
        if (release_raw) {
            while (!raw.empty()) {
                const unsigned i = pick(static_cast<unsigned>(raw.size()));
                alloc.deallocate(raw[i].first, raw[i].second / 8);
                raw.erase(raw.begin() + i);
            }
        }
    }
};

void random_twins() {
    unsigned seeds = 400;
    if (const char* env = std::getenv("XBUFFER_CHECKPOINT_SEEDS")) seeds = static_cast<unsigned>(std::strtoul(env, nullptr, 10));
    const auto cap = XUntypedBuffer::maximum_capacity(1u << 22).with_growth(XGrowPolicy::Automatic);
    std::string reused;
    for (unsigned seed = 0; seed != seeds; ++seed) {
        auto live = Bag::create(1u << 19, cap), twin = Bag::create(1u << 19, cap);
        Edits live_edits(seed), twin_edits(seed);
        // Before the scope: an existing directory (or none).
        const unsigned before = live_edits.pick(30);
        (void)twin_edits.pick(30);
        live_edits.run(live, live.plain_root(), before, true);
        twin_edits.run(twin, twin.plain_root(), before, true);
        const unsigned inside = 1 + live_edits.pick(40);
        (void)twin_edits.pick(40);
        require(twin.edit([&](CheckpointBag& r) { twin_edits.run(twin, r, inside, true); }), "twin edit");
        std::array<std::string, modes.size()> expected;
        for (std::size_t m = 0; m != modes.size(); ++m) expected[m] = twin.save_verified({.emission = modes[m]});
        require(live.edit([&](CheckpointBag& r) {
            live_edits.run(live, r, inside, true);
            for (std::size_t m = 0; m != modes.size(); ++m) {
                const XSaveOptions opt{.emission = modes[m], .scoped_checkpoint = true};
                reused.clear();
                if (reused.capacity() < (1u << 19)) reused.reserve(1u << 19);
                require(bool(live.try_save_verified_into(reused, opt)) && reused == expected[m],
                        "checkpoint into a reused output equals the closed twin");
                auto fresh = live.try_save_verified(opt);
                require(fresh && *fresh == expected[m], "checkpoint into a new output equals the closed twin");
            }
            require(bool(Bag::try_load(expected[0], cap)), "full receiver accepts the checkpoint");
            require_directory(expected[0]);
            auto copy = live.try_checkpoint();
            require(copy && copy->save_verified({.emission = XWireEmission::dense}) == expected[0],
                    "try_checkpoint equals the closed twin");
        }), "live edit");
        require(live.save_verified({.emission = XWireEmission::dense}) == expected[0], "closed scope equals the twin");
    }
    std::printf("scoped checkpoint: %u random twins equal\n", seeds);
}

// ---- Failures ---------------------------------------------------------------

void no_directory_space() {
    constexpr auto size = XWIRE_PAYLOAD_BEGIN + sizeof(CheckpointCoin) + 8u;
    auto purse = Coin::create(size, XUntypedBuffer::maximum_capacity(size));
    require(purse.edit([&](CheckpointCoin& r) {
        r.value = 39;
        auto alloc = purse.raw().allocator<std::uint64_t>();
        alloc.deallocate(alloc.allocate(1), 1);
        // No room for the directory the retired block needs, in the twin
        // that closed its scope as here: the image is refused, the buffer
        // and the scope stay usable.
        auto image = purse.try_save_verified(dense);
        require(!image && image.code() == XErrc::capacity_exceeded, "unrepresentable image returns its error");
        auto copy = purse.try_checkpoint();
        require(copy && !copy->try_save_verified({.emission = XWireEmission::dense}), "its copy cannot save either");
        // With pin quarantine a compact save does not recompute the free
        // directory (it walks the live graph); builds without it keep the
        // ordinary compact path, which recomputes it first and needs room.
        if constexpr (detail::pin_quarantine) {
            auto compact = purse.try_save_compact();
            require(compact && bool(Coin::try_load(*compact)), "compact needs only the live root");
        }
    }), "capacity error leaves edit usable");
    if constexpr (detail::pin_quarantine) {
        auto compact = purse.try_save_compact();
        require(compact && Coin::load(*compact).plain_root().value == 39, "recover after release of tiny hole");
    }
}

// An owner record that cannot be registered is returned, in every build: a
// scoped save that writes from a settled copy registers the source's record
// and the copy's (try_checkpoint and deltas register none). The injected
// failure takes the same return as a null malloc of the record.
void owner_record_failure() {
    if constexpr (!detail::pin_quarantine) return;  // ordinary saves: as on main
    auto live = initial(), reference = initial();
    require(reference.edit(grow), "reference edit");
    require(live.edit([&](CheckpointTown& r) {
        grow(r);
        // The source's record (the source has none yet).
        detail::fail_next_registry_registration();
        auto image = live.try_save_verified(dense);
        const bool source_attempted = !detail::pending_registry_failure;
        detail::clear_registry_failures();
        require(source_attempted && !image && image.code() == XErrc::out_of_storage, "record failure returned");
        auto again = live.try_save_verified(dense);
        require(again && *again == reference.save_verified(dense), "next scoped save after the failure");
        // The copy's record: the source's is made, so the one registration
        // the save attempts is the copy's.
        require(live.raw().owner_identity() != nullptr, "source record");
        for (auto mode : modes) {
            detail::fail_next_registry_registration();
            auto copy_image = live.try_save_verified({.emission = mode, .scoped_checkpoint = true});
            const bool copy_attempted = !detail::pending_registry_failure;
            detail::clear_registry_failures();
            require(copy_attempted && !copy_image && copy_image.code() == XErrc::out_of_storage,
                    "copy's record failure returned");
            auto after = live.try_save_verified({.emission = mode, .scoped_checkpoint = true});
            require(after && *after == reference.save_verified({.emission = mode}),
                    "next scoped save after the copy's failure");
        }
        detail::fail_next_registry_registration();
        auto copy = live.try_checkpoint();
        detail::clear_registry_failures();
        require(copy && copy->save_verified({.emission = XWireEmission::dense}) == reference.save_verified(dense),
                "try_checkpoint registers nothing");
    }), "record failure edit");
}

// A held block whose listing fails is lost to reuse until the next image
// recovers it from the live graph: checkpoints inside the scope, and saves
// after it, are complete images a full receiver loads.
void unlisted_block() {
#if defined(__cpp_exceptions)
    if constexpr (detail::pin_quarantine) {
        auto live = Coin::create(65536, limit());
        live.plain_root().value = 5;
        auto alloc = live.raw().allocator<std::uint64_t>();
        auto* block = alloc.allocate(12);
        auto* listed = alloc.allocate(4);
        std::memset(block, 0x21, 96);
        std::memset(listed, 0x22, 32);
        require(live.edit([&](CheckpointCoin&) {
            fail_allocation_countdown = 1;
            alloc.deallocate(block, 12);
            const bool listing_failed = fail_allocation_countdown == 0;
            fail_allocation_countdown = 0;
            require(listing_failed, "the held-block list could not grow");
            alloc.deallocate(listed, 4);
            std::string out;
            out.reserve(65536);
            for (auto mode : modes) {
                const XSaveOptions opt{.emission = mode, .scoped_checkpoint = true};
                require(bool(live.try_save_verified_into(out, opt)), "checkpoint with an unlisted block");
                require(bool(Coin::try_load(out, limit())), "full receiver accepts it");
            }
            // A compact save does not recompute the free directory in the
            // scope: neither block becomes reusable before the scope closes.
            require(bool(live.try_save_compact()), "compact save with an unlisted block");
            auto* again = alloc.allocate(12);
            auto* other = alloc.allocate(4);
            require(again != block && other != listed, "held blocks are not reused in the scope");
            require(reinterpret_cast<const unsigned char*>(block)[0] == 0x21 &&
                    reinterpret_cast<const unsigned char*>(listed)[0] == 0x22, "the held blocks stay untouched");
            alloc.deallocate(again, 12);
            alloc.deallocate(other, 4);
        }), "unlisted edit");
        const auto after = live.save_verified({.emission = XWireEmission::dense});
        auto back = Coin::try_load(after, limit());
        require(back && back->plain_root().value == 5, "the next image recovers the block");
    }
#endif
}
}  // namespace

int main() {
    checkpoint_during_edit();
    replace_content_during_edit();
    reserved_directories();
    reserved_checkpoint_storage();
    no_directory_space();
    owner_record_failure();
    unlisted_block();
    random_twins();
    std::printf("scoped checkpoint: ok (pin quarantine %s)\n", detail::pin_quarantine ? "on" : "off");
}
