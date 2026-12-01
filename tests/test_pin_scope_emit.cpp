// Emitting inside a pin scope (edit, read, build). With XBUFFER_PIN_QUARANTINE
// (set by XBUFFER_HARDENED) a block retired in a scope waits in the quarantine
// until the scope closes, so an image, delta or clone made inside one would not
// be exactly covered by live blocks and holes: the image, delta and clone
// entries refuse with `borrowed` inside any scope, whether or not a block was
// retired, the buffer is not changed, no failure is recorded on it and the
// output is left empty. After the scope the same call succeeds, a full-tier
// receiver loads the result and a delta stream goes on. save_compact writes a
// new layout and is allowed in a scope. Other builds emit inside scopes as
// before. Built as test_pin_scope_emit (the configured build), _hardened,
// _noexc (try_* entries only) and _hardened_noexc.
#include <cstdio>
#include <cstring>
#include <string>
#include <string_view>
#include <vector>
#include "xbuffer.hpp"
using namespace xbuffer;

struct Player {
    std::int32_t id{0};
    std::int32_t level{0};
    XString name;
    XVector<std::int32_t> items;
};
XBUFFER_RECORD(Player, id, level, name, items)
XBUFFER_REGISTER_SCHEMA_NAME(Player, "test.pin_scope_emit.Player")

#define CHECK(c)                                                                     \
    do {                                                                             \
        if (!(c)) {                                                                  \
            std::fprintf(stderr, "FAIL %s:%d [%s, %s]: %s\n", __FILE__, __LINE__,      \
                         name, scope_name(scope), #c);                               \
            return false;                                                            \
        }                                                                            \
    } while (0)

namespace {
using Buf = XBuffer<Player>;
constexpr bool kRefuses = detail::pin_quarantine;
constexpr std::string_view kMessage = "a pin scope (edit, read, build) is open";

enum class Scope { edit_regrow, edit_quiet, read, build };
const char* scope_name(Scope s) {
    switch (s) {
    case Scope::edit_regrow: return "edit with a regrow";
    case Scope::edit_quiet: return "edit, nothing retired";
    case Scope::read: return "read";
    case Scope::build: return "build";
    }
    return "?";
}

Buf make_sender() {
    auto b = Buf::create(4096, XUntypedBuffer::maximum_capacity(8u << 20).with_growth(XGrowPolicy::Automatic));
    auto p = b.root();
    for (int i = 0; i < 8; ++i) p.items().push_back(i);
    p.name() = "a long name that lives on the heap after the items block";
    p.id() = 7;
    return b;
}

// Runs f() inside a scope of kind s on b; false when the scope failed.
template <class F>
bool in_scope(Buf& b, Scope s, F&& f) {
    switch (s) {
    case Scope::edit_regrow:
        return b.edit([&](Player& p) {
            for (int i = 0; i < 200; ++i) p.items.push_back(i);   // regrows: blocks retired in the scope
            f();
        });
    case Scope::edit_quiet:
        return b.edit([&](Player& p) {
            p.level += 1;
            f();
        });
    case Scope::read:
        b.read([&](const Player&) { f(); });
        return true;
    case Scope::build:
        return b.build<Player>([&](Player& p) {
            p.id = 9;
            p.name = "built again, with a name long enough for a heap block";
            for (int i = 0; i < 64; ++i) p.items.push_back(i);
            f();
        });
    }
    return false;
}

// The refusal as an XErrc: a thrown XException's code (unspecified when a
// `borrowed` refusal lacks the message), or the try_* entry's code.
template <class F>
XErrc thrown_code(F&& f) {
#if XBUFFER_NO_EXCEPTIONS
    (void)f;
    return XErrc::unspecified;   // throwing entries are not called without exceptions
#else
    try {
        f();
    } catch (const XException& e) {
        if (e.code() == XErrc::borrowed && std::string_view(e.what()).find(kMessage) == std::string_view::npos)
            return XErrc::unspecified;
        return e.code();
    }
    return XErrc::ok;
#endif
}
template <class R>
XErrc result_code(const R& r) {
    if (r) return XErrc::ok;
    if (r.code() == XErrc::borrowed && r.error().message.find(kMessage) == std::string::npos)
        return XErrc::unspecified;
    return r.code();
}

bool loads(const std::string& wire) {
    return !wire.empty() && bool(XUntypedBuffer::try_load_verified<Player>(wire));
}

std::string image_of(const XUntypedBuffer& b) {
    const auto bytes = b.bytes();
    return std::string(reinterpret_cast<const char*>(bytes.data()), bytes.size());
}
struct Snapshot {
    std::string bytes;
    const void* data = nullptr;
    explicit Snapshot(const XUntypedBuffer& b) : bytes(image_of(b)), data(b.bytes().data()) {}
    bool same(const XUntypedBuffer& b) const { return data == b.bytes().data() && image_of(b) == bytes; }
};

// ---- Image entries: emit(b, wire) writes the image into wire (an entry that
// returns the image clears wire first). raw: save(), whose bytes are not a
// verified wire. allowed: never refused.
struct ImageEntry {
    const char* name;
    XErrc (*emit)(Buf&, std::string&);
    bool throws;
    bool raw = false;
    bool allowed = false;
};

const ImageEntry kImageEntries[] = {
    {"XUntypedBuffer::save", [](Buf& b, std::string& w) { return thrown_code([&] { w.clear(); w = static_cast<XUntypedBuffer&>(b).save(); }); }, true, true},
    {"XUntypedBuffer::save_verified", [](Buf& b, std::string& w) { return thrown_code([&] { w.clear(); w = static_cast<XUntypedBuffer&>(b).save_verified<Player>(); }); }, true},
    {"XUntypedBuffer::save_verified_into", [](Buf& b, std::string& w) { return thrown_code([&] { static_cast<XUntypedBuffer&>(b).save_verified_into<Player>(w); }); }, true},
    {"XUntypedBuffer::try_save_verified", [](Buf& b, std::string& w) {
        auto r = static_cast<XUntypedBuffer&>(b).try_save_verified<Player>();
        w = r ? *r : std::string();
        return result_code(r);
    }, false},
    {"XUntypedBuffer::try_save_verified_into", [](Buf& b, std::string& w) { return result_code(static_cast<XUntypedBuffer&>(b).try_save_verified_into<Player>(w)); }, false},
    {"XBuffer::save_verified", [](Buf& b, std::string& w) { return thrown_code([&] { w.clear(); w = b.save_verified(); }); }, true},
    {"XBuffer::save_verified_into", [](Buf& b, std::string& w) { return thrown_code([&] { b.save_verified_into(w); }); }, true},
    {"XBuffer::try_save_verified", [](Buf& b, std::string& w) {
        auto r = b.try_save_verified();
        w = r ? *r : std::string();
        return result_code(r);
    }, false},
    {"XBuffer::try_save_verified_into", [](Buf& b, std::string& w) { return result_code(b.try_save_verified_into(w)); }, false},
    {"XBuffer::save_compact", [](Buf& b, std::string& w) { return thrown_code([&] { w.clear(); w = b.save_compact(); }); }, true, false, true},
    {"XBuffer::try_save_compact_into", [](Buf& b, std::string& w) { return result_code(b.try_save_compact_into(w)); }, false, false, true},
};

bool check_image(const ImageEntry& e, Scope scope) {
    const char* name = e.name;
    auto b = make_sender();
    std::string wire = "keep";
    XErrc in = XErrc::unspecified;
    bool unchanged = false, ok_in = false;
    const bool entered = in_scope(b, scope, [&] {
        const Snapshot before(b);
        in = e.emit(b, wire);
        unchanged = before.same(b);
        ok_in = b.ok();
    });
    CHECK(entered && b.ok() && ok_in);
    if (kRefuses && !e.allowed) {
        CHECK(in == XErrc::borrowed);
        CHECK(wire.empty());
        CHECK(unchanged);
        CHECK(!b.pinned());
        wire = "keep";
        CHECK(e.emit(b, wire) == XErrc::ok);   // after the scope: the same call succeeds
    } else {
        CHECK(in == XErrc::ok);   // an image made inside the scope
    }
    CHECK(e.raw ? !wire.empty() : loads(wire));
    return true;
}

// ---- Delta entries: emit(b, baseline, delta) writes the delta into delta.
struct DeltaEntry {
    const char* name;
    XErrc (*emit)(Buf&, XDeltaBaseline&, std::string&);
    bool throws;
};

// The span overloads write into memory filled with 'k': on a refusal it must
// be untouched (and delta is left empty).
std::vector<char>& span_memory() {
    static std::vector<char> m(1u << 16);
    return m;
}
XErrc span_result(XErrc code, std::size_t n, std::string& delta) {
    auto& m = span_memory();
    if (code == XErrc::ok) {
        delta.assign(m.data(), n);
        return code;
    }
    for (char c : m)
        if (c != 'k') return XErrc::unspecified;
    delta.clear();
    return code;
}
std::span<char> fresh_span() {
    auto& m = span_memory();
    std::memset(m.data(), 'k', m.size());
    return std::span<char>(m);
}

const DeltaEntry kDeltaEntries[] = {
    {"XUntypedBuffer::save_delta", [](Buf& b, XDeltaBaseline& base, std::string& d) {
        return thrown_code([&] { d.clear(); d = static_cast<XUntypedBuffer&>(b).save_delta<Player>(base); });
    }, true},
    {"XUntypedBuffer::save_delta_into(string)", [](Buf& b, XDeltaBaseline& base, std::string& d) {
        return thrown_code([&] { (void)static_cast<XUntypedBuffer&>(b).save_delta_into<Player>(d, base); });
    }, true},
    {"XUntypedBuffer::save_delta_into(span)", [](Buf& b, XDeltaBaseline& base, std::string& d) {
        std::size_t n = 0;
        const XErrc code = thrown_code([&] { n = static_cast<XUntypedBuffer&>(b).save_delta_into<Player>(fresh_span(), base); });
        return span_result(code, n, d);
    }, true},
    {"XUntypedBuffer::try_save_delta", [](Buf& b, XDeltaBaseline& base, std::string& d) {
        auto r = static_cast<XUntypedBuffer&>(b).try_save_delta<Player>(base);
        d = r ? *r : std::string();
        return result_code(r);
    }, false},
    {"XUntypedBuffer::try_save_delta_into(string)", [](Buf& b, XDeltaBaseline& base, std::string& d) {
        return result_code(static_cast<XUntypedBuffer&>(b).try_save_delta_into<Player>(d, base));
    }, false},
    {"XUntypedBuffer::try_save_delta_into(span)", [](Buf& b, XDeltaBaseline& base, std::string& d) {
        auto r = static_cast<XUntypedBuffer&>(b).try_save_delta_into<Player>(fresh_span(), base);
        return span_result(result_code(r), r ? *r : 0, d);
    }, false},
    {"XBuffer::save_delta", [](Buf& b, XDeltaBaseline& base, std::string& d) {
        return thrown_code([&] { d.clear(); d = b.save_delta(base); });
    }, true},
    {"XBuffer::save_delta_into(string)", [](Buf& b, XDeltaBaseline& base, std::string& d) {
        return thrown_code([&] { (void)b.save_delta_into(d, base); });
    }, true},
    {"XBuffer::save_delta_into(span)", [](Buf& b, XDeltaBaseline& base, std::string& d) {
        std::size_t n = 0;
        const XErrc code = thrown_code([&] { n = b.save_delta_into(fresh_span(), base); });
        return span_result(code, n, d);
    }, true},
    {"XBuffer::try_save_delta", [](Buf& b, XDeltaBaseline& base, std::string& d) {
        auto r = b.try_save_delta(base);
        d = r ? *r : std::string();
        return result_code(r);
    }, false},
    {"XBuffer::try_save_delta_into(string)", [](Buf& b, XDeltaBaseline& base, std::string& d) {
        return result_code(b.try_save_delta_into(d, base));
    }, false},
    {"XBuffer::try_save_delta_into(span)", [](Buf& b, XDeltaBaseline& base, std::string& d) {
        auto r = b.try_save_delta_into(fresh_span(), base);
        return span_result(result_code(r), r ? *r : 0, d);
    }, false},
};

bool same_state(Buf& sender, Buf& replica) {
    return sender.save_verified() == replica.save_verified();
}

bool check_delta(const DeltaEntry& e, Scope scope) {
    const char* name = e.name;
    auto b = make_sender();
    Buf rep(4096, XUntypedBuffer::maximum_capacity(8u << 20));
    XDeltaBaseline base;
    XDeltaCursor cursor;
    std::string d;
    CHECK(e.emit(b, base, d) == XErrc::ok && !d.empty());   // the key delta, outside any scope
    CHECK(rep.try_apply_delta_verified(d, cursor));
    d = "keep";
    XErrc in = XErrc::unspecified;
    bool unchanged = false, ok_in = false;
    const bool entered = in_scope(b, scope, [&] {
        const Snapshot before(b);
        in = e.emit(b, base, d);
        unchanged = before.same(b);
        ok_in = b.ok();
    });
    CHECK(entered && b.ok() && ok_in);
    if (kRefuses) {
        CHECK(in == XErrc::borrowed);
        CHECK(d.empty());
        CHECK(unchanged);
        d = "keep";
        CHECK(e.emit(b, base, d) == XErrc::ok);   // after the scope: the delta of the scope's changes
    } else {
        CHECK(in == XErrc::ok);   // a delta made inside the scope
    }
    if (!d.empty()) CHECK(rep.try_apply_delta_verified(d, cursor));
    CHECK(same_state(b, rep));
    // The stream goes on: the next change's delta follows the replica's state.
    b.root().level() = 1234;
    CHECK(e.emit(b, base, d) == XErrc::ok && !d.empty());
    const auto next = rep.try_apply_delta_verified(d, cursor);
    CHECK(next);
    CHECK(rep.read([](const Player& p) { return p.level; }) == 1234 && same_state(b, rep));
    return true;
}

// ---- Copy entries: copy(src, dst) copies src into dst (or a new buffer it
// then moves into dst).
struct CopyEntry {
    const char* name;
    XErrc (*copy)(const Buf&, Buf&);
    bool throws;
};

const CopyEntry kCopyEntries[] = {
    {"XUntypedBuffer::clone", [](const Buf& s, Buf& d) {
        return thrown_code([&] { static_cast<XUntypedBuffer&>(d) = static_cast<const XUntypedBuffer&>(s).clone(); });
    }, true},
    {"XUntypedBuffer::clone_into", [](const Buf& s, Buf& d) {
        return thrown_code([&] { static_cast<const XUntypedBuffer&>(s).clone_into(static_cast<XUntypedBuffer&>(d)); });
    }, true},
    {"XUntypedBuffer::try_clone", [](const Buf& s, Buf& d) {
        auto r = static_cast<const XUntypedBuffer&>(s).try_clone();
        if (r) static_cast<XUntypedBuffer&>(d) = std::move(*r);
        return result_code(r);
    }, false},
    {"XUntypedBuffer::try_clone_into", [](const Buf& s, Buf& d) {
        return result_code(static_cast<const XUntypedBuffer&>(s).try_clone_into(static_cast<XUntypedBuffer&>(d)));
    }, false},
    {"XBuffer::clone", [](const Buf& s, Buf& d) { return thrown_code([&] { d = s.clone(); }); }, true},
    {"XBuffer::clone_into", [](const Buf& s, Buf& d) { return thrown_code([&] { s.clone_into(d); }); }, true},
    {"XBuffer::try_clone", [](const Buf& s, Buf& d) {
        auto r = s.try_clone();
        if (r) d = std::move(*r);
        return result_code(r);
    }, false},
    {"XBuffer::try_clone_into", [](const Buf& s, Buf& d) { return result_code(s.try_clone_into(d)); }, false},
};

bool check_copy(const CopyEntry& e, Scope scope) {
    const char* name = e.name;
    auto b = make_sender();
    auto dst = Buf::create(4096, XUntypedBuffer::maximum_capacity(8u << 20));
    dst.root().id() = 99;
    XErrc in = XErrc::unspecified;
    bool unchanged = false, dst_unchanged = false, ok_in = false;
    const bool entered = in_scope(b, scope, [&] {
        const Snapshot before(b);
        const Snapshot dst_before(dst);
        in = e.copy(b, dst);
        unchanged = before.same(b);
        dst_unchanged = dst_before.same(dst);
        ok_in = b.ok();
    });
    CHECK(entered && b.ok() && ok_in);
    if (kRefuses) {
        CHECK(in == XErrc::borrowed);
        CHECK(unchanged && dst_unchanged);
        CHECK(dst.ok() && dst.read([](const Player& p) { return p.id; }) == 99);
        CHECK(e.copy(b, dst) == XErrc::ok);   // after the scope: the same call succeeds
    } else {
        CHECK(in == XErrc::ok);   // a copy made inside the scope
    }
    // The copy holds the source's content and sends images a full-tier
    // receiver loads.
    CHECK(dst.ok() && loads(dst.save_verified()));
    CHECK(dst.save_verified() == b.save_verified());
    return true;
}
} // namespace

int main() {
    bool ok = true;
    int checked = 0;
    const Scope scopes[] = {Scope::edit_regrow, Scope::edit_quiet, Scope::read, Scope::build};
    for (Scope s : scopes) {
        for (const auto& e : kImageEntries) {
            if (e.throws && XBUFFER_NO_EXCEPTIONS) continue;
            ok = check_image(e, s) && ok;
            ++checked;
        }
        if (s == Scope::build) continue;   // build starts the content over: no delta stream across it
        for (const auto& e : kDeltaEntries) {
            if (e.throws && XBUFFER_NO_EXCEPTIONS) continue;
            ok = check_delta(e, s) && ok;
            ++checked;
        }
        for (const auto& e : kCopyEntries) {
            if (e.throws && XBUFFER_NO_EXCEPTIONS) continue;
            ok = check_copy(e, s) && ok;
            ++checked;
        }
    }
    std::printf("test_pin_scope_emit (%s, %s): %d cases %s\n", kRefuses ? "pin quarantine: refused" : "emits in scopes",
                XBUFFER_NO_EXCEPTIONS ? "no exceptions" : "exceptions", checked, ok ? "passed" : "FAILED");
    return ok ? 0 : 1;
}
