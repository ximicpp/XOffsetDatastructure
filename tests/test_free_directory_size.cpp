// A received free directory has at least two entries (docs/WIRE_FORMAT.md
// sections 4 and 5). The allocator keeps an unused entry after each insertion
// only from two entries up, and the library never writes a smaller directory;
// every check of a received one refuses it: the full check of a load or
// reload, the in-place check of a delta, and a checked table of free blocks
// (XBufferCore::inband_adopt_table). A two-entry directory is accepted, and
// the buffer then allocates and retires as any other. XCheck::admit takes the
// free state as the sender's promise, as before.
//
// Built with XBUFFER_FORCE_FULL_CHECK=0 so that admit is the real admit path
// (test_receiver_forced covers the forced full check and the view). No
// exception of its own: also built as test_free_directory_size_noexc, and as
// test_free_directory_size_hardened.
#define XBUFFER_FORCE_FULL_CHECK 0
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <map>
#include <span>
#include <string>
#include <vector>
#include "../xbuffer_receiver.hpp"
using namespace xbuffer;

struct FdRoot {
    std::uint32_t seq{};
    XString name;
    XVector<std::uint32_t> inventory;
    XVector<XString> tags;
};
XBUFFER_RECORD_DERIVED(FdRoot, (), seq, name, inventory, tags)
XBUFFER_REGISTER_SCHEMA_NAME(FdRoot, "test.FreeDirectorySizeRoot")

// Nested containers for free blocks whose bodies are not zero.
struct NzItem {
    std::uint32_t id{};
    XString label;
    XVector<std::uint32_t> tags;
};
XBUFFER_RECORD_DERIVED(NzItem, (), id, label, tags)
XBUFFER_REGISTER_SCHEMA_NAME(NzItem, "test.FreeDirectorySizeItem")

struct NzRoot {
    std::uint32_t seq{};
    XString name;
    XVector<XString> names;
    XVector<NzItem> items;
    XVector<XVector<std::uint32_t>> grid;
};
XBUFFER_RECORD_DERIVED(NzRoot, (), seq, name, names, items, grid)
XBUFFER_REGISTER_SCHEMA_NAME(NzRoot, "test.FreeDirectorySizeNested")

static_assert(XBufferCore::inband_dir_cap_min == 2);
static_assert(!detail::force_full_check);

namespace {
int failures = 0;
void need(bool ok, const std::string& what) {
    if (!ok) {
        std::fprintf(stderr, "FAIL: %s\n", what.c_str());
        ++failures;
    }
}

constexpr std::size_t kMax = std::size_t(1) << 22;
MaximumCapacity cap() { return maximum_capacity(kMax).with_growth(XGrowPolicy::Automatic); }

std::uint32_t get32(const std::string& s, std::size_t at) {
    std::uint32_t v;
    std::memcpy(&v, s.data() + at, 4);
    return v;
}
void put32(std::string& s, std::size_t at, std::uint32_t v) { std::memcpy(s.data() + at, &v, 4); }

constexpr std::size_t kUsedAt = offsetof(XWireHeader, used_bytes);
constexpr std::size_t kExtentsAt = offsetof(XWireHeader, extent_count);
constexpr std::size_t kDirAt = offsetof(XWireHeader, free_dir);
constexpr std::size_t kFreeBytesAt = offsetof(XWireHeader, free_bytes);

// An empty directory of `cap` entries at `at` (n = 0, every entry unused).
void write_directory(std::string& w, std::size_t at, std::uint32_t entries) {
    put32(w, at, 0);
    put32(w, at + 4, entries);
    for (std::uint32_t k = 0; k < entries; ++k) {
        put32(w, at + 8 + 8 * k, 0xFFFFFFFFu);
        put32(w, at + 12 + 8 * k, 0);
    }
}

// The source content: `name_chars` characters of name (a heap block of
// name_chars + 1 bytes rounded up to 8 when above 10), four values.
std::string compact_wire(std::size_t name_chars) {
    auto src = XBuffer<FdRoot>::create(4096, cap());
    need(src.edit([&](FdRoot& r) {
             r.seq = 7;
             r.name = std::string(name_chars, 'n').c_str();
             for (std::uint32_t i = 0; i < 4; ++i) r.inventory.push_back(100 + i);
         }),
         "source edit");
    auto w = src.save_compact();
    need(get32(w, kExtentsAt) == 0 && get32(w, kDirAt) == 0 && get32(w, kFreeBytesAt) == 0 &&
             get32(w, kUsedAt) == w.size(),
         "the compact wire is dense, without free blocks");
    return w;
}

// The compact wire with an empty directory of `entries` entries appended at
// its end: the image's only free region.
std::string directory_at_end(std::uint32_t entries) {
    std::string w = compact_wire(3);
    const auto used = static_cast<std::uint32_t>(w.size());
    const std::uint32_t bytes = 8 + 8 * entries;
    w.resize(used + bytes);
    write_directory(w, used, entries);
    put32(w, kUsedAt, used + bytes);
    put32(w, kDirAt, used);
    put32(w, kFreeBytesAt, 0);
    return w;
}

// A directory inside the image: the name's heap block (between the root and
// the inventory's block) becomes an empty directory of `entries` entries, the
// name an empty string (a zero head).
std::string directory_inside(std::uint32_t entries) {
    const std::uint32_t bytes = 8 + 8 * entries;
    const std::string w0 = compact_wire(bytes - 1);
    auto loaded = XBuffer<FdRoot>::try_load(w0, cap());
    need(bool(loaded), "the compact source loads");
    if (!loaded) return w0;
    std::size_t head = 0, block = 0;
    loaded->read([&](const FdRoot& r) {
        const char* base = loaded->raw().data();
        head = std::size_t(reinterpret_cast<const char*>(&r.name) - base);
        block = std::size_t(r.name.data() - base);
    });
    std::string w = w0;
    need(block > head && block + bytes < w.size(), "the name's block lies inside the image");
    std::memset(w.data() + head, 0, sizeof(XString));
    write_directory(w, block, entries);
    put32(w, kDirAt, static_cast<std::uint32_t>(block));
    put32(w, kFreeBytesAt, 0);
    return w;
}

bool invalid_free_blocks(const XError& e) {
    return e.code == XErrc::invalid_payload && e.message.find("invalid free blocks") != std::string::npos;
}

// Every entry that takes the full check refuses `w`; the destinations are as
// after any refused wire.
void full_check_refuses(const std::string& w, const std::string& what) {
    XReceiver<XLink::from_client> client(cap());
    XReceiver<XLink::server_peer> peer(cap());
    {
        auto r = client.load<FdRoot, XCheck::full>(w);
        need(!r && invalid_free_blocks(r.error()), what + ": XReceiver<from_client>::load<full>");
    }
#if XBUFFER_CHECK_UPLINK
    {
        auto r = client.load<FdRoot>(w);
        need(!r && invalid_free_blocks(r.error()), what + ": XReceiver<from_client>::load (default)");
    }
#endif
    {
        auto r = peer.load<FdRoot, XCheck::full>(w);
        need(!r && invalid_free_blocks(r.error()), what + ": XReceiver<server_peer>::load<full>");
    }
    {
        auto r = client.load_untyped<FdRoot, XCheck::full>(w);
        need(!r && invalid_free_blocks(r.error()), what + ": load_untyped<full>");
    }
    {
        // A destination that held a root: empty after the refusal.
        auto dst = XUntypedBuffer::create<FdRoot>(4096, cap());
        need(bool(client.reload<FdRoot, XCheck::full>(dst, compact_wire(3))), what + ": reload of the good wire");
        auto st = client.reload<FdRoot, XCheck::full>(dst, w);
        need(!st && invalid_free_blocks(st.error()), what + ": XReceiver::reload<full>");
        need(!dst.has_root<FdRoot>(), what + ": a refused reload left a root");
        need(bool(client.reload<FdRoot, XCheck::full>(dst, compact_wire(3))), what + ": reload after the refusal");
    }
    {
        XBuffer<FdRoot> typed(XUntypedBuffer::create<FdRoot>(4096, cap()));
        auto st = client.reload<XCheck::full>(typed, w);
        need(!st && invalid_free_blocks(st.error()) && !typed.has_root(), what + ": typed XReceiver::reload<full>");
    }
    {
        auto r = XBuffer<FdRoot>::try_load(w, cap());
        need(!r && invalid_free_blocks(r.error()), what + ": XBuffer<T>::try_load");
    }
#if !XBUFFER_NO_EXCEPTIONS
    {
        bool threw = false;
        try {
            (void)XBuffer<FdRoot>::load(w, cap());
        } catch (const XException& e) {
            threw = e.code() == XErrc::invalid_payload;
        }
        need(threw, what + ": XBuffer<T>::load");
    }
#endif
    {
        auto r = XUntypedBuffer::try_load_verified<FdRoot>(w, cap());
        need(!r && invalid_free_blocks(r.error()), what + ": XUntypedBuffer::try_load_verified<T>");
    }
    {
        auto dst = XUntypedBuffer::create<FdRoot>(4096, cap());
        auto st = dst.try_reload_verified<FdRoot>(w);
        need(!st && invalid_free_blocks(st.error()) && !dst.has_root<FdRoot>(), what + ": try_reload_verified<T>");
    }
    {
        // Direct reload: the wire written into the buffer in place.
        auto dst = XUntypedBuffer::create<FdRoot>(4096, cap());
        auto begun = dst.try_begin_verified_reload<FdRoot>(get32(w, kUsedAt), get32(w, kExtentsAt));
        need(bool(begun), what + ": try_begin_verified_reload");
        if (begun) {
            auto image = begun->image_bytes();
            need(image.size() == w.size(), what + ": direct reload image size");
            std::memcpy(image.data(), w.data(), image.size());
            begun->complete(image.size(), 0);
            auto st = begun->try_finish();
            need(!st && invalid_free_blocks(st.error()) && !dst.has_root<FdRoot>(), what + ": direct reload");
        }
    }
    {
        // admit (a trusted link) takes the free state as the sender's
        // promise and does not read it: accepted, as before (the buffer is
        // not edited).
        auto r = peer.load<FdRoot>(w);
        need(bool(r), what + ": admit on a trusted link");
        if (r) r->read([&](const FdRoot& root) { need(root.seq == 7, what + ": admitted content"); });
        auto dst = XUntypedBuffer::create<FdRoot>(4096, cap());
        need(bool(peer.reload<FdRoot>(dst, w)), what + ": admit reload on a trusted link");
    }
    {
        // A view never allocates and does not read the free directory.
        auto v = client.view<FdRoot, XCheck::bounds>(w);
        need(bool(v), what + ": a bounds view");
    }
}

// The expected content after the edits of exercise().
struct Expected {
    std::uint32_t seq = 7;
    std::string name;
    std::vector<std::uint32_t> inventory;
    std::vector<std::string> tags;
};

bool holds(XBuffer<FdRoot>& b, const Expected& e) {
    bool same = false;
    b.read([&](const FdRoot& r) {
        same = r.seq == e.seq && std::string(r.name.c_str()) == e.name && r.name.size() == e.name.size() &&
               r.inventory.size() == e.inventory.size() && r.tags.size() == e.tags.size();
        for (std::size_t i = 0; same && i < e.inventory.size(); ++i) same = r.inventory[i] == e.inventory[i];
        for (std::size_t i = 0; same && i < e.tags.size(); ++i) same = std::string(r.tags[i].c_str()) == e.tags[i];
    });
    return same;
}

// Edits that retire blocks of several sizes (name 16 -> 32 -> 304 -> 128,
// inventory 16 -> 32 -> 64 -> 128, tags 48 -> 96, each tag's block) and
// allocate again from what they freed.
void exercise(XBuffer<FdRoot>& b, Expected& e, const std::string& what) {
    std::size_t sizes = 0;
    std::map<std::uint32_t, int> retired;
    const auto note_free = [&] {
        b.raw().for_each_free_block([&](XBufferCore::WireHole h) { ++retired[h.bytes]; });
    };
    need(b.edit([&](FdRoot& r) { r.inventory.reserve(8); }, 4096), what + ": reserve");
    note_free();
    need(b.edit([&](FdRoot& r) { r.name = std::string(20, 'a').c_str(); }, 4096), what + ": name 20");
    e.name = std::string(20, 'a');
    note_free();
    need(b.edit([&](FdRoot& r) { r.name = std::string(300, 'x').c_str(); }, 4096), what + ": name 300");
    e.name = std::string(300, 'x');
    note_free();
    need(b.edit([&](FdRoot& r) {
             for (std::uint32_t i = 0; i < 20; ++i) r.inventory.push_back(200 + i);
             for (int i = 0; i < 5; ++i) r.tags.emplace_back(("tag number " + std::to_string(i)).c_str());
         }, 4096),
         what + ": grow");
    for (std::uint32_t i = 0; i < 20; ++i) e.inventory.push_back(200 + i);
    for (int i = 0; i < 5; ++i) e.tags.push_back("tag number " + std::to_string(i));
    note_free();
    need(b.edit([&](FdRoot& r) {
             r.name = "short";
             r.name = std::string(120, 'y').c_str();
             r.tags.erase(r.tags.begin() + 1);
             r.tags.emplace_back("a tag long enough for a heap block of its own");
             r.seq = 8;
         }, 4096),
         what + ": churn");
    e.name = std::string(120, 'y');
    e.tags.erase(e.tags.begin() + 1);
    e.tags.push_back("a tag long enough for a heap block of its own");
    e.seq = 8;
    note_free();
    sizes = retired.size();
    need(sizes >= 3, what + ": blocks of at least three sizes were retired (" + std::to_string(sizes) + ")");
    need(b.raw().free_table_complete(), what + ": the free table stays complete");
    need(holds(b, e), what + ": content after the edits");
}

// The two-entry twins: accepted; edits give the right content; the saved
// result passes the full check again.
void two_entries_accepted(const std::string& w, const std::string& what) {
    XReceiver<XLink::from_client> client(cap());
    auto loaded = client.load<FdRoot, XCheck::full>(w);
    need(bool(loaded), what + ": the full check accepts a two-entry directory");
    if (!loaded) return;
    XBuffer<FdRoot> b = std::move(*loaded);
    Expected e;
    b.read([&](const FdRoot& r) {
        e.name = r.name.c_str();
        for (auto v : r.inventory) e.inventory.push_back(v);
    });
    exercise(b, e, what);
    const std::string saved = b.save_verified();
    auto again = client.load<FdRoot, XCheck::full>(saved);
    need(bool(again), what + ": the saved result passes the full check");
    if (again) need(holds(*again, e), what + ": the saved result's content");
    // The same through a reload into a buffer that held other content.
    auto dst = XUntypedBuffer::create<FdRoot>(4096, cap());
    need(bool(client.reload<FdRoot, XCheck::full>(dst, compact_wire(3))), what + ": reload of the source");
    need(bool(client.reload<FdRoot, XCheck::full>(dst, w)), what + ": reload of the two-entry wire");
}

// ---- Deltas ---------------------------------------------------------------
std::string varint(std::uint32_t v) {
    std::string out;
    for (; v >= 0x80; v >>= 7) out += char(0x80 | (v & 0x7F));
    return out + char(v);
}

// A block-frame delta (docs/DELTA_SYNC.md) that writes `pokes` (image offset,
// bytes) as the next delta of the cursor's stream; with `used` nonzero it
// sets used_end too (EXTENT).
std::string poke_delta(const XDeltaCursor& cur, std::uint32_t used,
                       const std::vector<std::pair<std::size_t, std::string>>& pokes) {
    std::map<std::size_t, std::map<unsigned, char>> blocks;  // 64-byte block -> byte -> value
    for (const auto& [at, bytes] : pokes)
        for (std::size_t k = 0; k < bytes.size(); ++k) blocks[(at + k) / 64][unsigned((at + k) % 64)] = bytes[k];
    std::string section;
    std::size_t prev = 0;
    bool first = true;
    for (const auto& [block, writes] : blocks) {
        std::uint64_t mask = 0;
        std::string data;
        for (const auto& [i, value] : writes) {
            mask |= std::uint64_t(1) << i;
            data += value;
        }
        section += varint(std::uint32_t(first ? block : block - prev - 1));
        unsigned sel = 0;
        for (int w = 0; w < 8; ++w)
            if ((mask >> (8 * w)) & 0xFF) sel |= 1u << w;
        section += char(sel);
        for (int w = 0; w < 8; ++w)
            if ((mask >> (8 * w)) & 0xFF) section += char(mask >> (8 * w));
        section += data;
        prev = block;
        first = false;
    }
    std::string h = {'X', 'D', char(0x20), char(used != 0 ? 0x08 : 0x00)};
    const std::uint64_t stream = cur.stream();
    h.append(reinterpret_cast<const char*>(&stream), 8);
    h += varint(cur.version() + 1);
    if (used != 0) h += varint((used - 40) / 8);
    return h + varint(std::uint32_t(blocks.size())) + section;
}

std::string payload_of(const XUntypedBuffer& b) {
    return std::string(b.data(), static_cast<std::size_t>(b.arena()->used_end));
}

// A delta that appends an empty directory of `entries` entries at the
// replica's used_end and names it in the header.
std::string directory_delta(const XUntypedBuffer& rep, const XDeltaCursor& cur, std::uint32_t entries) {
    const auto used = static_cast<std::uint32_t>(rep.arena()->used_end);
    std::string dir(8 + 8 * entries, '\0');
    write_directory(dir, 0, entries);
    std::string header(8, '\0');
    put32(header, 0, used);
    put32(header, 4, 0);
    return poke_delta(cur, used + static_cast<std::uint32_t>(dir.size()), {{kDirAt, header}, {used, dir}});
}

void deltas() {
    XReceiver<XLink::from_client> client(cap());
    XReceiver<XLink::server_peer> peer(cap());
    // Key delta: a sender that admitted the one-entry wire (a trusted link)
    // sends it whole.
    {
        auto sender = peer.load_untyped<FdRoot>(directory_at_end(1));
        need(bool(sender), "key delta: the sender admits the wire");
        if (sender) {
            XDeltaBaseline base(11);
            const std::string key = sender->save_delta<FdRoot>(base);
            auto rep = XUntypedBuffer::create<FdRoot>(4096, cap());
            XDeltaCursor cur;
            auto st = client.apply_delta<FdRoot, XCheck::full>(rep, key, cur);
            need(!st && invalid_free_blocks(st.error()), "key delta with a one-entry directory refused");
            need(!rep.has_root<FdRoot>() && cur.empty(), "a refused key delta left a root or a cursor");
            // The two-entry sender's key delta applies.
            auto sender2 = peer.load_untyped<FdRoot>(directory_at_end(2));
            XDeltaBaseline base2(12);
            need(bool(sender2) && bool(client.apply_delta<FdRoot, XCheck::full>(rep, sender2->save_delta<FdRoot>(base2), cur)),
                 "key delta with a two-entry directory");
        }
    }
    // Later deltas onto a replica of the source content.
    auto src = XUntypedBuffer::create<FdRoot>(4096, cap());
    {
        auto& r = src.root<FdRoot>();
        r.seq = 7;
        r.name = "abc";
        for (std::uint32_t i = 0; i < 4; ++i) r.inventory.push_back(100 + i);
    }
    XDeltaBaseline base(13);
    auto rep = XUntypedBuffer::create<FdRoot>(4096, cap());
    XDeltaCursor cur;
    need(bool(client.apply_delta<FdRoot, XCheck::full>(rep, src.save_delta<FdRoot>(base), cur)), "replica key delta");
    src.root<FdRoot>().seq = 9;
    need(bool(client.apply_delta<FdRoot, XCheck::full>(rep, src.save_delta<FdRoot>(base), cur)), "replica delta");
    {
        const std::string before = payload_of(rep);
        const auto version = cur.version();
        auto st = client.apply_delta<FdRoot, XCheck::full>(rep, directory_delta(rep, cur, 1), cur);
        need(!st && invalid_free_blocks(st.error()), "a delta leaving a one-entry directory refused");
        need(payload_of(rep) == before && cur.version() == version && rep.has_root<FdRoot>(),
             "a refused delta changed the replica or the cursor");
    }
    {
        // The same with the whole check: a cursor whose map does not match
        // (a copy of the cursor on a clone) takes it.
        auto clone = rep.clone();
        XDeltaCursor copy = cur;
        const std::string before = payload_of(clone);
        auto st = client.apply_delta<FdRoot, XCheck::full>(clone, directory_delta(clone, copy, 1), copy);
        need(!st && invalid_free_blocks(st.error()), "whole check: a delta leaving a one-entry directory refused");
        need(payload_of(clone) == before && copy.version() == cur.version(),
             "whole check: a refused delta changed the replica or the cursor");
    }
    {
        // A two-entry directory the same way is accepted, and the replica
        // then allocates and retires.
        auto st = client.apply_delta<FdRoot, XCheck::full>(rep, directory_delta(rep, cur, 2), cur);
        need(bool(st), "a delta leaving a two-entry directory");
        need(rep.free_table_complete(), "the replica's free table after the two-entry delta");
        XBuffer<FdRoot> typed(std::move(rep));
        Expected e;
        e.seq = 9;
        e.name = "abc";
        e.inventory = {100, 101, 102, 103};
        exercise(typed, e, "replica");
        auto again = client.load<FdRoot, XCheck::full>(typed.save_verified());
        need(bool(again) && holds(*again, e), "the replica's saved result passes the full check");
    }
}

// ---- A checked table of free blocks ------------------------------------------
void checked_table() {
    for (std::uint32_t entries : {1u, 2u}) {
        const std::string w = directory_at_end(entries);
        const std::uint32_t dir = get32(w, kDirAt);
        // An unverified copy: the free state is unknown, the header words
        // cleared; the directory's bytes are still in the payload.
        XBufferCore core(w.data(), w.size(), cap());
        need(!core.free_table_complete() && core.inband_dir() == 0, "unverified copy");
        const std::string before(core.data(), static_cast<std::size_t>(core.arena()->used_end));
        const XBufferCore::WireHole hole{dir, 8 + 8 * entries};
        const auto adopted = core.inband_adopt_table(&hole, 1, true);
        const std::string after(core.data(), static_cast<std::size_t>(core.arena()->used_end));
        if (entries == 1) {
            need(adopted == XBufferCore::inband_adopted::rejected, "a checked one-entry directory adopted");
            need(after == before && !core.free_table_complete() && core.inband_dir() == 0,
                 "a rejected table changed the buffer");
            // replace_free_blocks records the region anew instead.
            core.replace_free_blocks({hole});
            need(core.free_table_complete() && core.inband_dir() != 0 && core.inband_dir() != dir,
                 "replace_free_blocks after the rejection");
            std::uint32_t entries_now = 0;
            std::memcpy(&entries_now, core.data() + core.inband_dir() + 4, 4);
            need(entries_now >= XBufferCore::inband_dir_cap_min, "the rebuilt directory's entries");
        } else {
            need(adopted == XBufferCore::inband_adopted::kept && core.inband_dir() == dir && core.free_table_complete(),
                 "a checked two-entry directory kept");
        }
        // Either way the allocator then works.
        void* blocks[6];
        const std::uint32_t sizes[6] = {16, 24, 40, 16, 64, 24};
        for (int i = 0; i < 6; ++i) blocks[i] = core.allocate_block(sizes[i], 8);
        for (int i = 0; i < 6; ++i) core.retire_block(blocks[i], sizes[i]);
        for (int i = 0; i < 6; ++i) blocks[i] = core.allocate_block(sizes[i], 8);
        need(core.free_table_complete(), "allocation after the checked table");
    }
}
// ---- Free blocks whose bytes past the first 8 are not zero -------------------
// The full check reads a free block's first 8 bytes only (docs/WIRE_FORMAT.md
// section 5); no value depends on the rest. Such bytes can end up in the
// spare capacity of a block allocated there; the values, the compact wire and
// the deltas are those of the twin whose free blocks are zero.

// The compact wire of `src` plus `per` free blocks of each size in `sizes`
// (bytes past the first 8 set to `fill`) and a directory after them.
std::string with_free_blocks(const std::string& compact, const std::vector<std::uint32_t>& sizes, unsigned per,
                             unsigned char fill) {
    std::string w = compact;
    std::uint32_t at = get32(w, kUsedAt), free_bytes = 0;
    std::vector<std::uint32_t> heads(sizes.size(), 0);
    for (std::size_t k = 0; k < sizes.size(); ++k)
        for (unsigned j = 0; j < per; ++j) {
            const std::uint32_t b = sizes[k];
            w.resize(at + b);
            std::memset(w.data() + at, 0, 8);
            std::memset(w.data() + at + 8, fill, b - 8);
            put32(w, at, heads[k]);  // the previous block of this size
            heads[k] = at;
            at += b;
            free_bytes += b;
        }
    const auto entries = static_cast<std::uint32_t>(sizes.size()) + 1u;
    const std::uint32_t dir = at;
    w.resize(dir + 8 + 8 * entries);
    write_directory(w, dir, entries);
    put32(w, dir, entries - 1u);
    for (std::size_t k = 0; k < sizes.size(); ++k) {
        put32(w, dir + 8 + 8 * k, sizes[k]);
        put32(w, dir + 12 + 8 * k, heads[k]);
    }
    put32(w, kUsedAt, dir + 8 + 8 * entries);
    put32(w, kDirAt, dir);
    put32(w, kFreeBytesAt, free_bytes);
    return w;
}

void nested_edits(NzRoot& m) {
    m.name = "a name long enough to leave the inline form, 0123456789";
    m.names.resize(5);
    for (std::uint32_t i = 0; i < 5; ++i) m.names[i] = std::string(3 + 7 * i, char('a' + i)).c_str();
    m.names.emplace_back();
    m.names.pop_back();
    m.names.pop_back();
    m.names.resize(9);
    m.items.resize(3);
    for (std::uint32_t i = 0; i < 3; ++i) {
        m.items[i].id = i;
        m.items[i].label = "label label label label";
        m.items[i].tags.resize(4 + i);
    }
    m.items.emplace_back();
    m.items.erase(m.items.begin());
    m.items.resize(6);
    m.grid.resize(4);
    for (std::uint32_t i = 0; i < 4; ++i) m.grid[i].assign(2 + 3 * i, 7u + i);
    m.grid.insert(m.grid.begin() + 1, XVector<std::uint32_t>{});
    m.grid.resize(2);
    m.grid.resize(7);
}

std::string values_of(XBuffer<NzRoot>& b) {
    std::string s;
    b.read([&](const NzRoot& m) {
        s = std::to_string(m.seq) + "|" + std::string(m.name.view()) + "|";
        for (const auto& n : m.names) s += std::string(n.view()) + ",";
        s += "|";
        for (const auto& it : m.items) {
            s += std::to_string(it.id) + ":" + std::string(it.label.view()) + ":";
            for (auto t : it.tags) s += std::to_string(t) + " ";
            s += ",";
        }
        s += "|";
        for (const auto& g : m.grid) {
            for (auto v : g) s += std::to_string(v) + " ";
            s += ",";
        }
    });
    return s;
}

std::string image_of(XBuffer<NzRoot>& b) { return payload_of(b.raw()); }

// Values, compact wire and the outcome of every step for one fill.
std::string nonzero_bodies(unsigned char fill) {
    const std::string what = "free block bodies " + std::to_string(unsigned(fill));
    auto src = XBuffer<NzRoot>::create(4096, cap());
    need(src.edit([](NzRoot& m) {
             m.seq = 7;
             m.name = "abc";
         }),
         what + ": source");
    std::vector<std::uint32_t> sizes;
    for (std::uint32_t b = 16; b <= 256; b += 8) sizes.push_back(b);
    sizes.push_back(2048);  // three adjacent ones form a free run of 6 KiB
    const std::string wire = with_free_blocks(src.save_compact(), sizes, 3, fill);
    XReceiver<XLink::from_client> client(cap());
    auto loaded = client.load<NzRoot, XCheck::full>(wire);
    need(bool(loaded), what + ": the full check accepts the wire");
    if (!loaded) return {};
    XBuffer<NzRoot> b = std::move(*loaded);
    std::string out;
    // The edits on a copy, delivered as a key delta and a delta with the
    // digest: the replica's image is the sender's.
    for (const bool touched : {false, true}) {
        XBuffer<NzRoot> s = b.clone();
        XDeltaBaseline base;
        XDeltaCursor cur;
        XDeltaOptions opt;
        opt.digest = true;
        opt.touched_only = touched;
        XBuffer<NzRoot> rep(XUntypedBuffer(4096, cap()));
        need(bool(client.apply_delta<XCheck::full>(rep, s.save_delta(base, opt), cur)), what + ": key delta");
        need(image_of(rep) == image_of(s), what + ": replica image after the key delta");
        need(s.edit([&](NzRoot& m) {
                 nested_edits(m);
                 if (touched) s.touch(m);
             }),
             what + ": edits");
        auto st = client.apply_delta<XCheck::full>(rep, s.save_delta(base, opt), cur);
        need(bool(st), what + ": delta after the edits" + (st ? "" : ": " + st.error().message));
        need(image_of(rep) == image_of(s), what + ": replica image after the delta");
        need(values_of(rep) == values_of(s), what + ": replica values");
        // The default save, through the full check again.
        auto again = client.load<NzRoot, XCheck::full>(s.save_verified());
        need(bool(again) && values_of(*again) == values_of(s), what + ": the saved result passes the full check");
        out += values_of(s) + "#" + s.save_compact() + "#";
    }
    return out;
}

void nonzero_free_block_bodies() {
    const std::string zero = nonzero_bodies(0x00);
    need(!zero.empty(), "zero bodies: a result");
    need(nonzero_bodies(0x41) == zero, "bodies of 0x41: values or compact wire differ from zero bodies");
    need(nonzero_bodies(0xFF) == zero, "bodies of 0xFF: values or compact wire differ from zero bodies");
}
} // namespace

int main() {
    const std::string one_end = directory_at_end(1);
    need(one_end.size() == compact_wire(3).size() + 16, "the one-entry wire: the compact wire and 16 bytes");
    full_check_refuses(one_end, "one-entry directory at the end");
    full_check_refuses(directory_inside(1), "one-entry directory inside the image");
    two_entries_accepted(directory_at_end(2), "two-entry directory at the end");
    two_entries_accepted(directory_inside(2), "two-entry directory inside the image");
    deltas();
    checked_table();
    nonzero_free_block_bodies();
    if (failures) {
        std::fprintf(stderr, "test_free_directory_size: %d failure(s)\n", failures);
        return 1;
    }
    std::puts("test_free_directory_size: ok");
    return 0;
}
