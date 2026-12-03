// save_compact_into<T>(out, options, xassign(target, source)...): the wire of
// the root with each target subobject replaced by a copy of its source,
// written straight from the parts. For random fuzz models (sources and the
// draft in different buffers, holes, slack, inline and heap strings):
//   - byte-identical to: clone the draft, assign every target from its
//     source, save_compact with the same options (tight and slack);
//   - the draft and every source are unchanged;
//   - any output string (empty, tiny, reused, holding stale bytes, one byte
//     short) gives
//     the same bytes;
//   - a target that is the root, a nested member, or reads from the draft
//     itself works; overlapping targets, a target outside the root and a
//     target that is not a member subobject are rejected, and after every
//     rejection the output is empty.
// Fixed cases: a target with implicit padding is written with zero padding
// (whatever the source's padding bytes hold); heap strings of every length
// class (copied in 8-byte words: the source block holds capacity + 1 bytes
// padded to 8) give the same bytes as save_compact.
#include "fuzz/v2_fuzz_core.hpp"

namespace cmp {
struct Pod { std::uint8_t tag{}; std::uint64_t value{}; };                 // 7 padding bytes
struct Named { std::uint16_t id{}; xo::XString name; xo::XVector<std::uint32_t> ids; }; // 6 padding bytes
struct Root {
    std::uint32_t version{};                                                // 4 padding bytes
    Pod pod;
    Pod pods[3];
    Named named;
    Named other;
    xo::XVector<Named> list;
};
struct Loadout {
    std::uint64_t tick{};
    Pod skills[3][7];
    xo::XVector<std::uint32_t> reserves;
    xo::XString guild;
    Named party;
};
} // namespace cmp
XBUFFER_RECORD_DERIVED(cmp::Pod, (), tag, value)
XBUFFER_RECORD_DERIVED(cmp::Named, (), id, name, ids)
XBUFFER_RECORD_DERIVED(cmp::Root, (), version, pod, pods, named, other, list)
XBUFFER_REGISTER_SCHEMA_NAME(cmp::Root, "test.save_composed.root")
XBUFFER_RECORD(cmp::Loadout, tick, skills, reserves, guild, party)
XBUFFER_REGISTER_SCHEMA_NAME(cmp::Loadout, "test.save_composed.loadout")
static_assert(xo::has_implicit_padding_v<cmp::Pod> && xo::has_implicit_padding_v<cmp::Named>);

namespace {
void need(bool ok, const std::string& what) { if (!ok) fail(what); }

constexpr xo::XCompactOptions kTight{.slack_div = 0};

template <class Assign>
std::string reference(Buffer& draft, xo::XCompactOptions options, Assign&& assign) {
    auto clone = typed_load(draft.save_verified());
    if (!clone) fail("clone of the draft rejected");
    assign(clone->plain_root());
    return clone->save_compact(options);
}

// One composing call, three outputs: a string (the existing form), a span
// and an offset in a string (the experimental forms). Each returns the wire size.
struct Framed { std::string& out; std::size_t offset; };
template <class Buf, class... A>
std::size_t compose_into(Buf& draft, std::string& out, xo::XCompactOptions options, const A&... assigns) {
    draft.save_compact_into(out, options, assigns...);
    return out.size();
}
template <class Buf, class... A>
std::size_t compose_into(Buf& draft, std::span<char> out, xo::XCompactOptions options, const A&... assigns) {
    return draft.save_compact_into(out, options, assigns...);
}
template <class Buf, class... A>
std::size_t compose_into(Buf& draft, Framed out, xo::XCompactOptions options, const A&... assigns) {
    return draft.save_compact_at(out.out, out.offset, options, assigns...);
}

template <class Compose>
void outputs_agree(const std::string& want, Compose&& compose, const std::string& where) {
    std::string empty;
    compose(empty);
    need(empty == want, where + ": composed wire differs (empty output)");
    std::string tiny;
    tiny.reserve(1);
    compose(tiny);
    need(tiny == want, where + ": composed wire differs (tiny output)");
    std::string stale(want.size() * 2 + 64, char(0xA5)); // stale bytes must not survive
    compose(stale);
    need(stale == want, where + ": composed wire differs (stale output)");
    compose(stale);                                       // reused capacity
    need(stale == want, where + ": composed wire differs (reused output)");
    std::string near_miss;                                // runs out at the end
    near_miss.reserve(want.size() - 1);
    near_miss.assign(near_miss.capacity(), char(0x5A));
    compose(near_miss);
    need(near_miss == want, where + ": composed wire differs (near-miss output)");
    std::string packet(want.size() + 9, 'P');
    auto dst = std::span<char>(packet).subspan(5, want.size());
    auto small = dst.first(want.size() - 1);
    need(compose(small) == want.size() && packet.find_first_not_of('P') == std::string::npos,
         where + ": short composed packet retained");
    need(compose(dst) == want.size() && packet.compare(5, want.size(), want) == 0 &&
         packet.starts_with("PPPPP") && packet.ends_with("PPPP"), where + ": composed packet differs");
    std::string roomy(std::size_t(1) << 20, 'R');        // no measuring walk in a large slot
    auto large = std::span<char>(roomy);
    need(compose(large) == want.size() && roomy.compare(0, want.size(), want) == 0 &&
         roomy.find_first_not_of('R', want.size()) == std::string::npos, where + ": large packet differs");
    // The offset form: the same bytes after a kept prefix, in place of a
    // stale suffix, in storage that has room and in storage that must grow.
    const std::string prefix("HDR\0\1", 5);
    for (const std::size_t stale : {std::size_t{0}, std::size_t{7}, want.size() + 40}) {
        std::string framed = prefix;
        framed.append(stale, char(0xC3));
        Framed at{framed, prefix.size()};
        need(compose(at) == want.size() && framed == prefix + want, where + ": framed wire differs");
    }
    std::string reserved = prefix;
    reserved.reserve(prefix.size() + want.size());
    const auto* storage = reserved.data();
    Framed at{reserved, prefix.size()};
    need(compose(at) == want.size() && reserved == prefix + want && reserved.data() == storage,
         where + ": framed wire in reserved storage differs or reallocated");
}

template <class F>
bool throws(F&& f) {
    try { f(); } catch (const xo::XException&) { return true; }
    return false;
}

std::size_t composed_cases = 0;

void check(Buffer& draft, Buffer& a, Buffer& b, const std::string& where) {
    // Nothing here, save_verified (used by the references) included, may
    // change any of the three buffers.
    (void)draft.save_verified(); (void)a.save_verified(); (void)b.save_verified();
    const auto draft_before = draft.raw().copy_bytes();
    const auto a_before = a.raw().copy_bytes();
    const auto b_before = b.raw().copy_bytes();
    auto& d = draft.plain_root();
    for (const auto options : {kTight, xo::XCompactOptions{}}) {
        const std::string w = where + (options.slack_div ? " (slack)" : " (tight)");
        // Members from two other buffers.
        {
            const auto want = reference(draft, options, [&](fz::Root& r) { r.items = a.plain_root().items; r.title = b.plain_root().title; });
            outputs_agree(want, [&](auto& out) {
                return compose_into(draft, out, options, xo::xassign(d.items, a.plain_root().items), xo::xassign(d.title, b.plain_root().title));
            }, w + " items+title");
            const std::string header("B\0\0\0\1", 5);
            std::string queue = header;
            auto items = xo::xassign(d.items, a.plain_root().items);
            auto title = xo::xassign(d.title, b.plain_root().title);
            const auto n = draft.save_compact_at(queue, header.size(), options, items, title);
            need(n == want.size() && queue == header + want, w + ": first framed wire");
            queue += header;
            const auto offset = queue.size();
            queue.append(want.size() + 17, 'Q');
            auto result = draft.raw().try_save_compact_at<fz::Root>(
                queue, offset, options, items, title);
            need(result && *result == n && queue == header + want + header + want,
                 w + ": replace second frame and discard old suffix");
            auto loaded = typed_load(want);
            need(bool(loaded), w + ": composed wire rejected by load_verified");
            ++composed_cases;
        }
        // The whole root.
        {
            const auto want = a.save_compact(options);
            outputs_agree(want, [&](auto& out) { return compose_into(draft, out, options, xo::xassign(d, a.plain_root())); },
                          w + " root");
        }
        // Scalars and a source inside the draft itself (simultaneous: the
        // swap reads both sources as they were).
        {
            const auto want = reference(draft, options, [&](fz::Root& r) {
                auto items_copy = typed_load(draft.save_verified());
                r.epoch = 77;
                r.tags = items_copy->plain_root().tags;
                r.items = a.plain_root().items;
            });
            const std::uint64_t epoch = 77;
            outputs_agree(want, [&](auto& out) {
                return compose_into(draft, out, options, xo::xassign(d.epoch, epoch), xo::xassign(d.tags, d.tags),
                                        xo::xassign(d.items, a.plain_root().items));
            }, w + " scalar+self");
        }
    }
    // Every rejection happens before a byte is written and leaves the
    // output empty (it held a previous wire).
    const auto previous = draft.save_compact(kTight);
    auto rejected = [&](auto&& compose, const std::string& what) {
        std::string o = previous;
        need(throws([&] { compose(o); }), where + ": " + what + " accepted");
        need(o.empty(), where + ": " + what + " left bytes in the output");
    };
    rejected([&](std::string& o) { draft.save_compact_into(o, kTight, xo::xassign(d, a.plain_root()), xo::xassign(d.items, a.plain_root().items)); },
             "nested targets");
    rejected([&](std::string& o) { draft.save_compact_into(o, kTight, xo::xassign(d.items, a.plain_root().items), xo::xassign(d.items, b.plain_root().items)); },
             "duplicate targets");
    rejected([&](std::string& o) { draft.save_compact_into(o, kTight, xo::xassign(a.plain_root().items, b.plain_root().items)); },
             "target outside the root");
    // Inside the root's bytes, but a field of a container head, not a member
    // subobject the walk reaches.
    const std::uint32_t size_source = 3;
    rejected([&](std::string& o) { draft.save_compact_into(o, xo::XCompactOptions{}, xo::xassign(d.items, a.plain_root().items), xo::xassign(d.title.size_, size_source)); },
             "target inside a container head");
    if (!d.items.empty())
        rejected([&](std::string& o) { draft.save_compact_into(o, kTight, xo::xassign(d.items[0].name, b.plain_root().title)); },
                 "target inside a container");
    need(draft.raw().copy_bytes() == draft_before, where + ": draft changed");
    need(a.raw().copy_bytes() == a_before && b.raw().copy_bytes() == b_before, where + ": a source changed");
}
using CmpBuffer = xo::XBuffer<cmp::Root>;

CmpBuffer make_cmp(std::uint32_t seed) {
    auto b = CmpBuffer::create(4096, xo::XUntypedBuffer::maximum_capacity(1u << 22).with_growth(xo::XGrowPolicy::Automatic));
    auto& r = b.plain_root();
    r.version = seed;
    r.pod.tag = std::uint8_t(seed);
    r.pod.value = seed * 11u;
    auto fill = [&](cmp::Named& n, std::uint32_t k) {
        n.id = std::uint16_t(k);
        n.name = std::string(k % 23, char('a' + k % 26));
        for (std::uint32_t i = 0; i < k % 5; ++i) n.ids.push_back(k * 100 + i);
    };
    for (std::uint32_t i = 0; i < 3; ++i) r.pods[i] = cmp::Pod{std::uint8_t(seed + i), seed * 7u + i};
    fill(r.named, seed + 1);
    fill(r.other, seed + 2);
    for (std::uint32_t i = 0; i < 6; ++i) fill(r.list.emplace_back(), seed + 10 + i);
    return b;
}

// An outgoing packet slot may share an image with a selected donor. Only
// the head and blocks read through the donor forbid a write to that slot.
void nearby_packet_slots() {
    auto draft = make_cmp(9);
    auto owner = make_cmp(17);
    auto sender = make_cmp(25);
    owner.plain_root().list[0].ids.resize(2048);
    auto& left = owner.plain_root().list[3];
    left.ids.push_back(888);
    sender.plain_root().named.name = "defending army with a separately stored name";
    auto wire = sender.save_compact(kTight);
    const auto wire_before = wire;
    xo::XReceiver<xo::XLink::from_client> rx(xo::XUntypedBuffer::maximum_capacity(1u << 22));
    auto view = rx.view<cmp::Root, xo::XCheck::bounds>(wire);
    need(bool(view), "packet donor wire rejected");
    const auto& right = view->root().named;
    auto& root = draft.plain_root();
    auto expected = draft.clone();
    expected.plain_root().named = left;
    expected.plain_root().other = right;
    const auto draft_before = draft.raw().copy_bytes();
    auto& unused = owner.plain_root().list[0].ids;
    auto slot = std::span<char>(reinterpret_cast<char*>(unused.data()), unused.size() * sizeof(std::uint32_t));
    for (const auto options : {kTight, xo::XCompactOptions{}, xo::XCompactOptions{.slack_div = 1}}) {
        const auto want = expected.save_compact(options);
        auto save = [&](std::span<char> out) {
            return draft.try_save_compact_into(out, options, xo::xassign(root.named, left), xo::xassign(root.other, right));
        };
        need(want.size() + 8 < slot.size(), "nearby packet fixture fits");
        std::fill(slot.begin(), slot.end(), 'P');
        const auto before = owner.raw().copy_bytes();
        // Check each donor, including a nested block of a read-only wire view.
        auto left_data = std::span<char>(reinterpret_cast<char*>(left.ids.data()), 1);
        const auto offset = right.name.view().data() - wire.data();
        auto right_data = std::span<char>(wire).subspan(offset + right.name.size() - 1, 1);
        for (auto block : {left_data, right_data}) {
            auto q = save(block.first(0));
            need(q && *q == want.size(), "zero-length span inside a selected block");
            auto result = save(block);
            need(!result && result.code() == xo::XErrc::invalid_state, "one-byte overlap with selected donor");
        }
        auto packet = slot.subspan(7, want.size());
        auto need_more = save(packet.first(packet.size() - 1));
        need(need_more && *need_more == want.size() && owner.raw().copy_bytes() == before && wire == wire_before,
             "nearby short packet or rejected overlap changed a donor");
        auto got = save(packet);
        std::string expected_slot(slot.size(), 'P');
        expected_slot.replace(7, want.size(), want);
        need(got && *got == want.size() && std::string_view(slot.data(), slot.size()) == expected_slot,
             "exact-fit packet in a separate donor block");
    }
    need(draft.raw().copy_bytes() == draft_before && wire == wire_before, "packet changed draft or donor wire");
}

void framed_errors_and_views() {
    auto draft = make_cmp(11);
    auto donor = make_cmp(21);
    auto& d = draft.plain_root();
    auto& src = donor.plain_root();
    const auto a = xo::xassign(d.named, src.named);
    const std::string previous("queue\0old", 9);
    auto out = previous;
    for (auto off : {out.size() + 1, (std::numeric_limits<std::size_t>::max)()}) {
        const auto bad = draft.try_save_compact_at(out, off, kTight, a);
        need(!bad && bad.code() == xo::XErrc::invalid_argument && out == previous, "bad frame offset");
    }
    auto rejects_at = [&](const auto&... assignments) {
        out = previous;
        auto bad = draft.try_save_compact_at(out, 6, kTight, assignments...);
        need(!bad && bad.code() == xo::XErrc::invalid_argument && out == previous.substr(0, 6),
             "invalid framed assignment kept stale suffix");
    };
    rejects_at(a, a);
    rejects_at(xo::xassign(src.other, src.named));
    rejects_at(xo::XAssign<cmp::Named>{&d.named, nullptr});
    auto wire = donor.save_compact(kTight);
    const auto snapshot = wire;
    xo::XReceiver<xo::XLink::from_client> rx(xo::XUntypedBuffer::maximum_capacity(1u << 22));
    auto view = rx.view<cmp::Root, xo::XCheck::bounds>(wire);
    need(bool(view), "framed donor view");
    const auto assignment = xo::xassign(d.named, view->root().named);
    auto overlap = draft.try_save_compact_at(wire, 5, kTight, assignment);
    need(!overlap && overlap.code() == xo::XErrc::invalid_state && wire == snapshot,
         "framed save changed its donor view");
    if constexpr (xo::detail::save_self_check) {   // the composing string form checks its inputs there only
        auto whole = draft.raw().try_save_compact_into<cmp::Root>(wire, kTight, assignment);
        need(!whole && whole.code() == xo::XErrc::invalid_state && wire == snapshot,
             "whole-string composition changed its donor view");
    }
    draft.raw().record_error(xo::XErrc::out_of_storage);
    if constexpr (xo::detail::save_self_check) {
        auto failed_alias = draft.try_save_compact_into(wire, kTight, assignment);
        need(!failed_alias && failed_alias.code() == xo::XErrc::invalid_state && wire == snapshot,
             "recorded failure cleared a live donor view");
    }
    {
        auto failed_alias = draft.try_save_compact_at(wire, 5, kTight, assignment);
        need(!failed_alias && failed_alias.code() == xo::XErrc::invalid_state && wire == snapshot,
             "recorded failure cleared a live donor view (framed)");
    }
    out = previous;
    auto failed = draft.try_save_compact_into(out, kTight, assignment);
    need(!failed && failed.code() == xo::XErrc::out_of_storage && out.empty(),
         "recorded failure kept a stale composed wire");
    draft.clear_error();
    out = previous;
    auto missing = draft.try_save_compact_into(out, kTight, xo::XAssign<cmp::Named>{&d.named, nullptr});
    need(!missing && missing.code() == xo::XErrc::invalid_argument && out.empty(),
         "whole-string compose accepted a missing source");
    auto expected = draft.clone();
    expected.plain_root().named = src.named;
    const auto want = expected.save_compact(kTight);
    out.reserve(1u << 18);
    const auto* storage = out.data();
    auto first = draft.try_save_compact_at(out, 0, kTight, assignment);
    need(first && *first == want.size() && out == want && out.data() == storage,
         "external view into a separate reserved frame");
    auto second = draft.try_save_compact_at(out, out.size(), kTight);
    need(second && out == want + draft.save_compact(kTight) && out.data() == storage,
         "append plain frame to existing framed wire");
    auto wrong = draft.raw().try_save_compact_at<cmp::Loadout>(out, 2);
    need(!wrong && out == want.substr(0, 2), "wrong root retained a framed suffix");
    out = previous;
    draft.raw().record_error(xo::XErrc::out_of_storage);
    auto sticky = draft.try_save_compact_at(out, 2, kTight);
    need(!sticky && sticky.code() == xo::XErrc::out_of_storage && out == previous.substr(0, 2),
         "framed save ignored a failed edit");
    draft.clear_error();
    auto owner = std::move(draft);
    out = previous;
    auto moved = draft.try_save_compact_at(out, 2, kTight);
    need(!moved && out == previous.substr(0, 2), "moved-from writer retained a framed suffix");
    auto retry = owner.try_save_compact_at(out, 2, kTight);
    need(retry && out == previous.substr(0, 2) + owner.save_compact(kTight), "moved owner failed to append");
}

// A target with implicit padding: the composed wire carries zero padding
// bytes even when the source's padding holds garbage (a Pod on the stack, a
// buffer member whose padding was scribbled), and otherwise equals assign +
// save_compact.
void padded_targets() {
    auto draft = make_cmp(1);
    auto src = make_cmp(40);
    (void)draft.save_verified(); (void)src.save_verified();
    auto& external = src.plain_root().list[3];
    need(!external.ids.empty(), "external vector fixture");
    const auto src_before = src.raw().copy_bytes();
    auto aliases = draft.try_save_compact_into(
        std::span<char>(reinterpret_cast<char*>(external.ids.data()), 1), {},
        xo::xassign(draft.plain_root().named, external));
    need(!aliases && aliases.code() == xo::XErrc::invalid_state && src.raw().copy_bytes() == src_before,
         "a packet overlapping a nested assignment block is rejected untouched");
    // Garbage in the padding of a source that lives in a buffer.
    auto* named_bytes = reinterpret_cast<unsigned char*>(&src.plain_root().other);
    for (const auto& r : xo::detail::padding_ranges<cmp::Named>)
        for (std::size_t k = 0; k < r.count; ++k) std::memset(named_bytes + r.offset + k * r.stride, 0xC3, r.bytes);
    cmp::Pod pod;
    std::memset(static_cast<void*>(&pod), 0x5A, sizeof pod);
    pod.tag = 9;
    pod.value = 99;
    const auto draft_before = draft.raw().copy_bytes();
    for (const auto options : {kTight, xo::XCompactOptions{}}) {
        auto clone = *typed_load<cmp::Root>(draft.save_verified());
        auto& c = clone.plain_root();
        c.pod = pod;
        c.pods[1] = pod;
        c.named = src.plain_root().other;
        c.other = src.plain_root().list[3];
        xo::detail::zero_implicit_padding(&c.pod);
        xo::detail::zero_implicit_padding(&c.pods[1]);
        xo::detail::zero_implicit_padding(&c.named);
        xo::detail::zero_implicit_padding(&c.other);
        const auto want = clone.save_compact(options);
        std::string out(want.size() + 32, char(0xA5));
        auto& d = draft.plain_root();
        draft.save_compact_into(out, options, xo::xassign(d.pod, pod), xo::xassign(d.pods[1], pod),
                                xo::xassign(d.named, src.plain_root().other), xo::xassign(d.other, src.plain_root().list[3]));
        need(out == want, std::string("padded targets: composed wire differs") + (options.slack_div ? " (slack)" : " (tight)"));
        auto loaded = *typed_load<cmp::Root>(out);
        const auto& l = loaded.plain_root();
        need(l.pod.tag == 9 && l.pod.value == 99 && l.pods[1].value == 99 && l.pods[2].value == d.pods[2].value &&
                 l.named.id == src.plain_root().other.id && l.named.name.view() == src.plain_root().other.name.view() &&
                 l.other.ids.size() == src.plain_root().list[3].ids.size(),
             "padded targets: loaded values differ");
        // The padding of every target in the wire is zero.
        const char* root = out.data() + xo::XWIRE_PAYLOAD_BEGIN; // the root is at 40, after the header
        auto zero_padding = [&](std::size_t at, const auto& ranges) {
            for (const auto& r : ranges)
                for (std::size_t k = 0; k < r.count; ++k)
                    for (std::size_t i = 0; i < r.bytes; ++i)
                        need(root[at + r.offset + k * r.stride + i] == 0, "padded targets: nonzero padding byte in the wire");
        };
        zero_padding(offsetof(cmp::Root, pod), xo::detail::padding_ranges<cmp::Pod>);
        zero_padding(offsetof(cmp::Root, pods) + sizeof(cmp::Pod), xo::detail::padding_ranges<cmp::Pod>);
        zero_padding(offsetof(cmp::Root, named), xo::detail::padding_ranges<cmp::Named>);
        zero_padding(offsetof(cmp::Root, other), xo::detail::padding_ranges<cmp::Named>);
    }
    need(draft.raw().copy_bytes() == draft_before, "padded targets: draft changed");
}

// Project several fixed fields from the current game tick into a save.
void inline_loadout() {
    using Loadout = xo::XBuffer<cmp::Loadout>;
    auto draft = Loadout::create(8192);
    auto& live = draft.plain_root();
    live.tick = 137;
    live.guild = "a guild stored outside the root";
    for (unsigned i = 0; i != 18; ++i) live.reserves.push_back(i * 13u);
    for (unsigned i = 0; i != 3; ++i)
        for (unsigned j = 0; j != 7; ++j)
            live.skills[i][j] = cmp::Pod{std::uint8_t(i + 2), 901u * i + 7u * j};

#if !XBUFFER_SCRUB_PADDING
    // A draft may have nonzero implicit padding. Replacing a whole row must
    // normalize the assigned records even when the other assignments have children.
    for (auto& skill : live.skills[1]) {
        auto* bytes = reinterpret_cast<unsigned char*>(&skill);
        std::fill(bytes + sizeof(skill.tag), bytes + offsetof(cmp::Pod, value), 0x3c);
    }
#endif
    cmp::Pod reward[7];
    // Give the donor records nonzero padding; every assigned record must
    // have canonical padding in the resulting wire.
    std::memset(static_cast<void*>(reward), 0x65, sizeof(reward));
    for (unsigned j = 0; j != 7; ++j) {
        reward[j].tag = std::uint8_t(90 + j);
        reward[j].value = 814u + j;
    }
    auto donor = Loadout::create(8192);
    auto& away = donor.plain_root();
    live.party.id = 13;
    live.party.name = "home";
    live.party.ids.push_back(13);
    away.party.id = 24;
    away.party.name = "visiting party with an external name";
    for (unsigned i = 0; i != 24; ++i) away.party.ids.push_back(41 + i);
    const auto donor_before = donor.raw().copy_bytes();
    const auto before = draft.raw().copy_bytes();
    for (unsigned row = 0; row != 3; ++row) {
        const unsigned other = (row + 1) % 3;
        for (unsigned col = 0; col != 7; ++col) {
            auto model = draft.clone();
            auto& expected = model.plain_root();
            // Assignments read their sources as they were on entry. One
            // source below lies in the row the same call will replace.
            expected.skills[other][col].value = live.skills[row][col].value;
            expected.tick = live.skills[other][col].value;
            for (unsigned j = 0; j != 7; ++j) {
                expected.skills[row][j] = reward[j];
                xo::detail::zero_implicit_padding(&expected.skills[row][j]);
            }
            for (const auto opts : {kTight, xo::XCompactOptions{}, xo::XCompactOptions{.slack_div = 1}}) {
                const auto want = model.save_compact(opts);
                const auto save = [&](auto& out) {
                    return compose_into(draft, out, opts, xo::xassign(live.skills[row], reward),
                        xo::xassign(live.skills[other][col].value, live.skills[row][col].value),
                        xo::xassign(live.tick, live.skills[other][col].value));
                };
                outputs_agree(want, save, "multidimensional row and scalar");
                auto restored = typed_load<cmp::Loadout>(want);
                need(restored && restored->plain_root().skills[row][col].value == reward[col].value,
                     "multidimensional row readback");
            }
        }
    }
    auto model = draft.clone();
    auto& expected = model.plain_root();
    // Model a whole-row assignment. Member writes alone preserve the old padding.
    std::memset(static_cast<void*>(expected.skills[1]), 0, sizeof(expected.skills[1]));
    for (unsigned j = 0; j != 7; ++j) {
        expected.skills[1][j].tag = reward[j].tag;
        expected.skills[1][j].value = reward[j].value;
    }
    expected.party = away.party;
    expected.guild = away.party.name;
    for (const auto opts : {kTight, xo::XCompactOptions{}}) {
        const auto want = model.save_compact(opts);
        outputs_agree(want, [&](auto& out) {
            return compose_into(draft, out, opts, xo::xassign(live.skills[1], reward),
                xo::xassign(live.party, away.party), xo::xassign(live.guild, away.party.name));
        }, "fixed row with separate dynamic assignments");
    }
    need(donor.raw().copy_bytes() == donor_before, "party donor changed");
    std::string original("packet prefix");
    auto invalid = draft.try_save_compact_into(std::span<char>(original), {},
        xo::xassign(live.skills[1], reward), xo::xassign(live.skills[1][2], reward[5]));
    need(!invalid && invalid.code() == xo::XErrc::invalid_argument && original == "packet prefix",
         "overlapping row and element were accepted");
    need(draft.raw().copy_bytes() == before, "loadout draft changed");
}

// Heap strings are copied in 8-byte words: the source block of a string
// with capacity c holds block_bytes_of(c + 1) bytes, a multiple of 8 and at
// least the c + 1 rounded up to 8 that the copy reads. Every length 11..80
// (each residue mod 8, tight capacity and spare capacity) gives the
// save_compact bytes.
void heap_string_words() {
    for (std::uint32_t c = 1; c < 200; ++c) {
        const auto block = xo::fixed_detail::block_bytes_of(c + 1);
        need(block % 8 == 0 && block >= ((std::size_t(c) + 8u) & ~std::size_t(7u)), "string block not padded to 8");
    }
    auto draft = make_cmp(2);
    auto src = make_cmp(3);
    std::string out;
    for (std::uint32_t n = 11; n <= 80; ++n) {
        auto& s = src.plain_root();
        s.named.name = std::string(n, char('A' + n % 26));
        s.other.name.reserve(n + n % 13);
        s.other.name = std::string(n, char('a' + n % 26));
        (void)src.save_verified();
        auto clone = *typed_load<cmp::Root>(draft.save_verified());
        clone.plain_root().named = s.named;
        clone.plain_root().other = s.other;
        const auto want = clone.save_compact(kTight);
        auto& d = draft.plain_root();
        draft.save_compact_into(out, kTight, xo::xassign(d.named, s.named), xo::xassign(d.other, s.other));
        need(out == want, "heap string of " + std::to_string(n) + " bytes: composed wire differs");
    }
}
} // namespace

// Every composed form refuses an assignment without a source or without a
// target (invalid_argument), for a fixed field, a record, a string and a
// container, alone or beside a valid assignment: the string form leaves an
// empty output, the span form an untouched span, the offset form the bytes
// before the offset. Nothing is written to the draft.
void null_assignments() {
    auto draft = make_cmp(31);
    auto donor = make_cmp(41);
    auto& d = draft.plain_root();
    const auto& s = donor.plain_root();
    const auto draft_before = draft.raw().copy_bytes();
    const std::string previous("queue\0old", 9);
    const std::string untouched(draft.save_compact(kTight).size() + 64, 'P');
    auto refused = [&](const std::string& what, const auto&... assignments) {
        std::string out = previous;
        auto whole = draft.try_save_compact_into(out, kTight, assignments...);
        need(!whole && whole.code() == xo::XErrc::invalid_argument && out.empty(), what + ": string form");
        need(throws([&] { draft.save_compact_into(out, kTight, assignments...); }), what + ": throwing string form");
        auto packet = untouched;
        auto span = draft.try_save_compact_into(std::span<char>(packet), kTight, assignments...);
        need(!span && span.code() == xo::XErrc::invalid_argument && packet == untouched, what + ": span form");
        auto query = draft.try_save_compact_into(std::span<char>(), kTight, assignments...);
        need(!query && query.code() == xo::XErrc::invalid_argument, what + ": size query");
        need(throws([&] { (void)draft.save_compact_into(std::span<char>(packet), kTight, assignments...); }) &&
             packet == untouched, what + ": throwing span form");
        out = previous;
        auto at = draft.try_save_compact_at(out, 6, kTight, assignments...);
        need(!at && at.code() == xo::XErrc::invalid_argument && out == previous.substr(0, 6), what + ": offset form");
        out = previous;
        need(throws([&] { (void)draft.save_compact_at(out, 6, kTight, assignments...); }) &&
             out == previous.substr(0, 6), what + ": throwing offset form");
        need(draft.raw().copy_bytes() == draft_before, what + ": draft changed");
    };
    using xo::XAssign;
    using Ids = xo::XVector<std::uint32_t>;
    refused("fixed field without source", XAssign<std::uint32_t>{&d.version, nullptr});
    refused("fixed field without target", XAssign<std::uint32_t>{nullptr, &s.version});
    refused("record without source", XAssign<cmp::Pod>{&d.pod, nullptr});
    refused("record without target", XAssign<cmp::Pod>{nullptr, &s.pod});
    refused("string without source", XAssign<xo::XString>{&d.named.name, nullptr});
    refused("string without target", XAssign<xo::XString>{nullptr, &s.named.name});
    refused("container without source", XAssign<Ids>{&d.named.ids, nullptr});
    refused("container without target", XAssign<Ids>{nullptr, &s.named.ids});
    refused("record container without source", XAssign<xo::XVector<cmp::Named>>{&d.list, nullptr});
    refused("string without source beside a fixed field", xo::xassign(d.version, s.version),
            XAssign<xo::XString>{&d.named.name, nullptr});
    refused("container without target beside a string", xo::xassign(d.other.name, s.other.name),
            XAssign<Ids>{nullptr, &s.named.ids});
}

int main(int argc, char** argv) {
    nearby_packet_slots();
    null_assignments();
    framed_errors_and_views();
    padded_targets();
    inline_loadout();
    heap_string_words();
    const std::size_t cases = argc > 1 ? std::stoul(argv[1]) : 300;
    std::mt19937_64 rng(argc > 2 ? std::stoull(argv[2]) : 20261024);
    for (std::size_t i = 0; i < cases; ++i) {
        auto make = [&] {
            auto w = build_wire(rng);
            auto b = typed_load(w);
            need(bool(b), "case " + std::to_string(i) + ": generated wire rejected");
            if (rng() % 2) mutate_valid(b->plain_root(), rng);
            return std::move(*b);
        };
        auto draft = make();
        auto a = make();
        auto b = make();
        check(draft, a, b, "case " + std::to_string(i));
    }
    std::cout << "test_save_composed: " << cases << " random cases, " << composed_cases
              << " composed wires byte-identical to assign + save_compact\n";
    return 0;
}
