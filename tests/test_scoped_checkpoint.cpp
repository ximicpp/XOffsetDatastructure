// A checkpoint taken during an edit must carry the free blocks of that
// moment, even when the live arena holds them until its outermost pin closes.
#include "../xoffsetdatastructure.hpp"
#include <array>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <vector>
#include <cstring>
using namespace XOffsetDatastructure;

struct CheckpointTown {
    std::uint64_t tick{};
    XVector<std::uint32_t> inventory;
    XString name;
};
XOFFSET_RECORD(CheckpointTown, tick, inventory, name)
XOFFSET_REGISTER_SCHEMA_NAME(CheckpointTown, "test.CheckpointTown")

struct CheckpointCoin { std::uint64_t value{}; };
XOFFSET_RECORD(CheckpointCoin, value)
XOFFSET_REGISTER_SCHEMA_NAME(CheckpointCoin, "test.CheckpointCoin")

namespace {
using Town = TypedXBuffer<CheckpointTown>;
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

auto limit() { return XBuffer::maximum_capacity(1u << 20); }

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

    void apply(const std::string& delta, const std::string& expected) {
        require(!delta.empty() && bool(replica.try_apply_delta_verified(delta, cursor)), "apply checkpoint delta");
        require(replica.save_verified(dense) == expected, "delta reconstructs exact checkpoint");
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
    const char* mapping = reuse.data();
    require(live.edit([&](CheckpointTown& r) {
        const auto* old = r.inventory.data();
        grow(r);
        live.touch(r);
        require(old != r.inventory.data(), "inventory did retire its old block");
        for (auto mode : modes) {
            const XSaveOptions option{.emission = mode, .scoped_checkpoint = true};
            const auto expected = reference.save_verified(option);
            std::string fresh;
            live.save_verified_into(fresh, option);
            require(fresh == expected && live.save_verified(option) == expected, "owning and fresh saves");
            fresh.reserve(16384);
            auto status = live.try_save_verified_into(fresh, option);
            auto own = live.try_save_verified(option);
            require(status && fresh == expected && own && *own == expected, "reused and result saves");
            require(bool(Town::try_load_verified(fresh, limit())), "full receiver accepts saved checkpoint");
        }
        require(live.save_compact() == reference.save_compact(), "compact graph");
        auto own = live.try_checkpoint();
        auto untyped = static_cast<const XBuffer&>(live).try_checkpoint();
        require(own && untyped && untyped->save_verified<CheckpointTown>(dense) == second, "fresh checkpoints");
        require(bool(live.try_checkpoint_into(reuse)), "checkpoint into a reused mapping");
        require(bool(static_cast<const XBuffer&>(live).try_checkpoint_into(other_size)), "checkpoint into different-sized owner");
        if constexpr (detail::pin_quarantine) {
            auto ordinary = live.try_clone();
            require(!ordinary && ordinary.code() == XErrc::borrowed, "checkpoint leaves ordinary scope policy intact");
        }
        for (Town* image : {&*own, &reuse, &other_size}) {
            require(image->save_verified(dense) == second, "clone has a complete and exact free directory");
            image->plain_root().tick = 999;
        }
        require(reuse.data() == mapping && r.tick == 2, "clone independence and reused mapping");

        copy.send(live, second);
        std::array<char, 1> short_buffer{'q'};
        auto needed = live.try_save_delta_into(std::span<char>(short_buffer), touches.base, checkpoint_delta);
        require(needed && *needed > 1 && short_buffer[0] == 'q', "span sizes the queued checkpoint");
        r.tick = 3;
        live.touch(r.tick);
        std::string queued(*needed, '\0');
        require(live.save_delta_into(std::span<char>(queued), touches.base, checkpoint_delta) == queued.size(), "span retry");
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

void replace_content_during_edit() {
    auto incoming = initial();
    incoming.plain_root().inventory[0] = 751;
    const auto saved = incoming.save_verified(dense);
    for (unsigned op = 0; op != 4; ++op) {
        auto dst = initial();
        require(dst.edit([&](CheckpointTown& previous) {
            grow(previous);
            // The replacement ends this lineage. Do not access previous again.
            if (op == 0) incoming.clone_into(dst);
            else if (op == 1) require(bool(incoming.try_clone_into(dst)), "replace by result clone");
            else if (op == 2) require(bool(dst.try_reload_verified(saved)), "replace by reload");
            else (void)dst.reset();
        }), "replacement edit closed");
        const auto final = dst.save_verified(dense);
        require(bool(Town::try_load_verified(final, limit())), "old quarantine did not retire replacement bytes");
        if (op == 3) require(dst.plain_root().inventory.empty(), "new root stayed empty");
        else require(final == saved, "replacement bytes survived old scope exit");
    }
}

// The reference closes each retirement before saving. The source retains the
// second group through the edit. Equal wires also check directory placement,
// size-class ordering and links between blocks of equal size.
void check_directory(std::vector<unsigned> existing, std::vector<unsigned> held) {
    using Coin = TypedXBuffer<CheckpointCoin>;
    auto live = Coin::create(131072, limit()), reference = Coin::create(131072, limit());
    auto prepare = [&](Coin& owner) {
        owner.plain_root().value = 73;
        auto* arena = owner.arena();
        auto allocate = [&](const std::vector<unsigned>& sizes) {
            std::vector<void*> blocks;
            for (const auto size : sizes) {
                auto* ptr = arena->allocate_aligned(size, 8);
                std::memset(ptr, 0x39, size);
                blocks.push_back(ptr);
            }
            return blocks;
        };
        const auto old = allocate(existing);
        auto blocks = allocate(held);
        for (std::size_t i = 0; i < old.size(); ++i) arena->deallocate(old[i], existing[i]);
        return blocks;
    };
    const auto live_blocks = prepare(live), reference_blocks = prepare(reference);
    for (std::size_t i = 0; i < held.size(); ++i) reference.arena()->deallocate(reference_blocks[i], held[i]);
    std::string out;
    out.reserve(131072);
    const char* const mapping = out.data();
    require(live.edit([&](CheckpointCoin&) {
        for (std::size_t i = 0; i < held.size(); ++i) live.arena()->deallocate(live_blocks[i], held[i]);
        for (auto mode : modes) {
            const XSaveOptions opt{.emission = mode, .scoped_checkpoint = true};
            out.clear();
            require(bool(live.try_save_verified_into(out, opt)), "save into cleared but reserved output");
            require(out == reference.save_verified(opt) && out.data() == mapping, "settled directory and output reuse");
            require(bool(Coin::try_load_verified(out, limit())), "receiver accepted directory and block links");
        }
        if constexpr (detail::pin_quarantine)
            require(*static_cast<const unsigned char*>(live_blocks.front()) == 0x39, "retired bytes survived saves");
    }), "directory edit");
    require(live.save_verified(dense) == reference.save_verified(dense), "settled source after directory edits");
}

void reserved_directories() {
    check_directory({}, {8});                          // first directory appended at the end
    check_directory({}, {40});                         // directory consumes the first retired block
    check_directory({}, {256, 96, 192, 96, 128, 96});  // hosted directory, insertion and chaining
    check_directory({128, 96, 192}, {192, 96, 64, 96, 128});
    check_directory({72, 8, 16, 24, 32, 40, 48, 56}, {80, 88, 96, 104});  // directory grows
    std::vector<unsigned> classes;
    for (unsigned size = 8; size <= 248; size += 8) classes.push_back(size);
    check_directory(classes, {128, 48, 16, 224});
    check_directory({}, {8192, 16384, 8192});          // sparse emission
}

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

void tight_wire_with_spare_inventory() {
    auto town = Town::create(2u << 20, XBuffer::maximum_capacity(2u << 20));
    town.plain_root().inventory.reserve(1u << 18);
    town.plain_root().inventory.push_back(42);
    std::string out;
    out.reserve(512);
    const auto* const storage = out.data();
    const auto capacity = out.capacity();
    const XCompactOptions tight{.slack_div = 0};
    require(bool(town.try_save_compact_into(out, tight)), "tight save of sparse inventory");
    require(out.data() == storage && out.capacity() == capacity, "reserve follows the compact wire size");
    const auto standalone = town.try_save_compact(tight);
    require(standalone && *standalone == out, "fresh and reused tight saves agree");
    auto restored = Town::try_load_verified(out, limit());
    require(restored && restored->plain_root().inventory.size() == 1 &&
            restored->plain_root().inventory[0] == 42, "only live inventory is transmitted");
}

void no_directory_space() {
    using Coin = TypedXBuffer<CheckpointCoin>;
    constexpr auto size = XWIRE_PAYLOAD_BEGIN + sizeof(CheckpointCoin) + 8u;
    auto purse = Coin::create(size, XBuffer::maximum_capacity(size));
    require(purse.edit([&](CheckpointCoin& r) {
        r.value = 39;
        auto* arena = purse.arena();
        arena->deallocate(arena->allocate_aligned(8, 8), 8);
        auto image = purse.try_save_verified(dense);
        require(!image && image.code() == XErrc::capacity_exceeded, "unrepresentable image returns its error");
        auto compact = purse.try_save_compact();
        require(compact && bool(Coin::try_load_verified(*compact)), "compact needs only the live root");
    }), "capacity error leaves edit usable");
    auto compact = purse.try_save_compact();
    require(compact && Coin::load(*compact).plain_root().value == 39, "recover after release of tiny hole");
}
}  // namespace

int main() {
    checkpoint_during_edit();
    replace_content_during_edit();
    no_directory_space();
    reserved_directories();
    reserved_checkpoint_storage();
    tight_wire_with_spare_inventory();
}
