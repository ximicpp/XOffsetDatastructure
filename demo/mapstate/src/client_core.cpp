// Map state demo: client network, SnapshotHolder, sampling script. OWNER: client thread.
#include "client_core.hpp"

#include "mapdemo/build_info.hpp"
#include "mapdemo/handshake.hpp"
#include "mapdemo/schema_probes.hpp"

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cinttypes>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <initializer_list>
#include <iterator>
#include <span>
#include <thread>
#include <utility>

namespace mapdemo::client {

// ---- options -----------------------------------------------------------------

const char* usage_text() {
    return "usage: mapdemo_client [--host 127.0.0.1] [--port 47701] [--headless] [--check | --no-check]\n"
           "                      [--buffers reuse|fresh] [--encoding zstd|compact|dense|cycle]\n"
           "                      [--events off|raw|zstd|zdict|batch|cycle] [--events-dict FILE]\n"
           "                      [--csv-dir DIR] [--auto-drag] [--screenshot-at F1,F2,...] [--evil]\n"
           "                      [--first-request-id N] [--edits N]\n"
           "       mapdemo_client --self-check [--csv-dir DIR]\n"
           "       mapdemo_client --replay CORPUS_DIR [--buffers reuse|fresh] [--csv-dir DIR]\n";
}

static Error bad_value(std::string_view flag, const char* text) {
    return Error{std::string(flag) + ": bad value '" + text + "'"};
}

static std::optional<long> parse_long(const char* text, long lo, long hi) {
    char* end = nullptr;
    errno = 0;
    long v = std::strtol(text, &end, 10);
    if (errno != 0 || end == text || *end != '\0' || v < lo || v > hi) return std::nullopt;
    return v;
}

Result<Options> parse_options(int argc, char** argv) {
    static constexpr std::string_view kWithValue[] = {"--host",     "--port",   "--csv-dir",       "--replay",
                                                      "--encoding", "--buffers", "--screenshot-at", "--events",
                                                      "--events-dict", "--first-request-id", "--edits"};
    Options o;
    for (int i = 1; i < argc; ++i) {
        std::string_view a = argv[i];
        const char* v = nullptr;
        if (std::find(std::begin(kWithValue), std::end(kWithValue), a) != std::end(kWithValue)) {
            if (i + 1 >= argc) return Error{std::string(a) + " needs a value"};
            v = argv[++i];
        }
        if (a == "--host") o.host = v;
        else if (a == "--port") {
            const auto port = parse_long(v, 1, 65535);
            if (!port) return bad_value(a, v);
            o.port = static_cast<std::uint16_t>(*port);
        }
        else if (a == "--headless") o.headless = true;
        else if (a == "--check") o.check = true;
        else if (a == "--no-check") o.check = false;
        else if (a == "--csv-dir") o.csv_dir = v;
        else if (a == "--auto-drag") o.auto_drag = true;
        else if (a == "--evil") o.evil = true;
        else if (a == "--self-check") o.self_check = true;
        else if (a == "--replay") o.replay_dir = v;
        else if (a == "--encoding") {
            if (std::string_view(v) == "cycle") {
                o.cycle_encodings = true;
            } else {
                const auto e = codec::parse_encoding(v);
                if (!e) return bad_value(a, v);
                o.encoding = *e;
                o.cycle_encodings = false;
            }
        }
        else if (a == "--events") {
            if (std::string_view(v) == "off") {
                o.events = Options::kEventsOff;
            } else {
                const auto m = codec::parse_event_mode(v);
                if (!m) return bad_value(a, v);
                o.events = *m;
            }
        }
        else if (a == "--events-dict") o.events_dict = v;
        else if (a == "--first-request-id") {
            const auto id = parse_long(v, 1, 1000000000);
            if (!id) return bad_value(a, v);
            o.first_request_id = static_cast<std::uint64_t>(*id);
        }
        else if (a == "--edits") {
            const auto n = parse_long(v, 0, 1000000);
            if (!n) return bad_value(a, v);
            o.edits = static_cast<std::uint32_t>(*n);
        }
        else if (a == "--buffers") {
            const auto m = parse_buffer_mode(v);
            if (!m) return bad_value(a, v);
            o.buffers = *m;
        }
        else if (a == "--screenshot-at") {
            std::string list = v;
            std::size_t start = 0;
            while (start <= list.size()) {
                std::size_t comma = list.find(',', start);
                std::string item = list.substr(start, comma == std::string::npos ? std::string::npos : comma - start);
                const auto frame = parse_long(item.c_str(), 0, 10000000);
                if (!frame) return bad_value(a, item.c_str());
                o.screenshot_at.push_back(static_cast<int>(*frame));
                if (comma == std::string::npos) break;
                start = comma + 1;
            }
            std::sort(o.screenshot_at.begin(), o.screenshot_at.end());
        } else if (a == "--help" || a == "-h") {
            o.help = true;
            return o;
        } else {
            return Error{"unknown option " + std::string(a)};
        }
    }
    return o;
}

// ---- SnapshotHolder ------------------------------------------------------------

double SnapshotHolder::replace(XUntypedBuffer&& next) {
    double destroy_us = clear();
    buf_.emplace(std::move(next));
    root_ = &buf_->root<ViewSnapshot>();
    return destroy_us;
}

Status SnapshotHolder::reload(const std::string& wire) {
    root_ = nullptr;
    if (buf_) {
        XStatus reloaded = buf_->try_reload_verified<ViewSnapshot>(wire);
        if (!reloaded) return xbuffer_error(reloaded.error());
    } else {
        XResult<XUntypedBuffer> loaded = XUntypedBuffer::try_load_verified<ViewSnapshot>(wire, cap_snapshot());
        if (!loaded) return xbuffer_error(loaded.error());
        buf_.emplace(std::move(*loaded));
    }
    root_ = &buf_->root<ViewSnapshot>();
    return {};
}

Result<double> SnapshotHolder::install(const std::string& wire, BufferMode mode, double* destroy_us) {
    metrics::Stopwatch sw;
    if (mode == BufferMode::Reuse) {
        MAPDEMO_TRY(reload(wire));
        return sw.us();
    }
    XResult<XUntypedBuffer> next = XUntypedBuffer::try_load_verified<ViewSnapshot>(wire, cap_snapshot());
    if (!next) return xbuffer_error(next.error());
    const double load_us = sw.us();
    const double d = replace(std::move(*next));
    if (destroy_us != nullptr) *destroy_us = d;
    return load_us;
}

Result<double> SnapshotHolder::apply_delta(const std::string& delta, XDeltaCursor& cursor) {
    metrics::Stopwatch sw;
    root_ = nullptr;
    if (!buf_) buf_.emplace(4096, cap_snapshot());
    XStatus applied = rx_.apply_delta<ViewSnapshot>(*buf_, delta, cursor);
    if (!applied) {
        buf_.reset();
        cursor.clear();
        return xbuffer_error(applied.error());
    }
    root_ = &buf_->root<ViewSnapshot>();
    return sw.us();
}
double SnapshotHolder::clear() {
    root_ = nullptr;
    if (!buf_) return 0;
    metrics::Stopwatch sw;
    buf_.reset();
    return sw.us();
}

// ---- presentation ----------------------------------------------------------------

std::uint32_t behavior_rgba(Behavior b) noexcept {
    switch (b) {
    case Behavior::Patrol: return 0x2EB82EFFu;   // green
    case Behavior::Hold: return 0xE6C619FFu;     // yellow
    case Behavior::Alert: return 0xE03131FFu;    // red
    }
    return 0x8C8C8CFFu;                          // out-of-range enum value: grey
}

const char* behavior_name(Behavior b) noexcept {
    switch (b) {
    case Behavior::Patrol: return "Patrol";
    case Behavior::Hold: return "Hold";
    case Behavior::Alert: return "Alert";
    }
    return "?";
}

void build_draw_items(const ViewSnapshot& snapshot, const Rect& camera, std::vector<DrawItem>& out) {
    out.clear();
    for (const VisibleUnit& u : snapshot.units) {
        if (!rules::contains(camera, u.pos)) continue;   // snapshot rect may lag the camera
        out.push_back(DrawItem{u.pos.x - camera.min.x, u.pos.y - camera.min.y, behavior_rgba(u.behavior)});
    }
}

const char* category_name(net::ViewCategory c) noexcept {
    switch (c) {
    case net::ViewCategory::Normal: return "normal";
    case net::ViewCategory::FullScene: return "full";
    case net::ViewCategory::Empty: return "empty";
    }
    return "?";
}

Rect clamp_view(Rect r, const Rect& scene) noexcept {
    float w = std::min(r.max.x - r.min.x, scene.max.x - scene.min.x);
    float h = std::min(r.max.y - r.min.y, scene.max.y - scene.min.y);
    r.min.x = std::clamp(r.min.x, scene.min.x, scene.max.x - w);
    r.min.y = std::clamp(r.min.y, scene.min.y, scene.max.y - h);
    r.max.x = r.min.x + w;
    r.max.y = r.min.y + h;
    return r;
}

// ---- write-back ------------------------------------------------------------------

EditSummary apply_client_edit(ViewSnapshot& s, std::uint64_t seq) {
    EditSummary e;
    // Remove an element from the middle (order of the others kept).
    if (s.units.size() != 0) {
        e.erased_id = s.units[s.units.size() / 2].id;
        s.units.stable_erase_if([&](const VisibleUnit& u) { return u.id == e.erased_id; });
    }
    // Scalars: hp stays in 50..100, behavior goes round 0..2.
    if (s.units.size() != 0) {
        VisibleUnit& first = s.units[0];
        first.hp = first.hp >= 100 ? 50 : first.hp + 1;
        first.behavior = static_cast<Behavior>((static_cast<std::uint32_t>(first.behavior) + 1) % 3);
        e.changed_id = first.id;
    }
    // Add one: an id no server unit has, at the rect centre, with a name
    // too long to be stored inline.
    e.added_id = kEditIdBase + static_cast<std::uint32_t>(seq % kEditIdBase);
    char name[48];
    const int n = std::snprintf(name, sizeof name, "client-edit-%08" PRIu64, seq);
    VisibleUnit& added = s.units.emplace_back();
    added.id = e.added_id;
    added.hp = 75;
    added.pos = Point{s.rect.min.x + (s.rect.max.x - s.rect.min.x) * 0.5f,
                      s.rect.min.y + (s.rect.max.y - s.rect.min.y) * 0.5f};
    added.behavior = static_cast<Behavior>(seq % 3);
    added.name = std::string_view(name, std::size_t(n));
    // A short (inline) name made long: the string moves into the arena.
    for (VisibleUnit& u : s.units) {
        if (u.name.view().size() >= 16) continue;
        const std::string longer = std::string(u.name.view()) + "-renamed-by-client";
        u.name = std::string_view(longer);
        e.renamed_id = u.id;
        break;
    }
    return e;
}

// ---- CheckLog ----------------------------------------------------------------------

void CheckLog::pass(const std::string& name, std::uint64_t n) { entries_[name].pass += n; }

void CheckLog::fail(const std::string& name, const std::string& detail) {
    Entry& e = entries_[name];
    if (e.fail++ == 0) e.first_failure = detail;
}

void CheckLog::note(const std::string& name, const std::string& detail) { entries_[name].note = detail; }

bool CheckLog::all_ok() const {
    for (const auto& [name, e] : entries_)
        if (e.fail != 0) return false;
    return true;
}

static std::string csv_field(std::string s) {
    for (char& c : s)
        if (c == ',' || c == '\n' || c == '\r') c = ';';
    return s;
}

static std::string entry_detail(std::uint64_t pass, std::uint64_t fail, const std::string& first, const std::string& note) {
    std::string d = "pass=" + std::to_string(pass) + " fail=" + std::to_string(fail);
    if (!note.empty()) d += " " + note;
    if (fail != 0) d += " first: " + first;
    return d;
}

void CheckLog::print(std::FILE* out) const {
    for (const auto& [name, e] : entries_)
        std::fprintf(out, "check %-22s %s  %s\n", name.c_str(), e.fail ? "FAIL" : "pass",
                     entry_detail(e.pass, e.fail, e.first_failure, e.note).c_str());
}

bool CheckLog::write_csv(const std::string& path) const {
    metrics::CsvFile f;
    if (!f.open(path, "check,result,detail")) return false;
    for (const auto& [name, e] : entries_)
        f.row(name + "," + (e.fail ? "fail" : "pass") + "," +
              csv_field(entry_detail(e.pass, e.fail, e.first_failure, e.note)));
    return true;
}

// ---- Session ---------------------------------------------------------------------

std::string join_path(const std::string& dir, const char* file) {
    if (dir.empty()) return file;
    return dir.back() == '/' ? dir + file : dir + "/" + file;
}

// The Hello label: program and build (schema version included), for A's log.
static std::string hello_label() { return "mapdemo_client " + build_info(); }

// Connects to A and sends `hello`; returns A's answer (HelloAck or Error). A
// port forwarder (docker -p, a VM's or an emulator's) can accept the
// connection before A listens and then close it, so a close before any
// answer is retried like a refused connect, for up to 5 s.
static Result<net::Frame> connect_hello(net::Conn& c, const Options& opt, const std::string& hello) {
    const std::uint64_t give_up = net::now_ns() + 5000000000ull;
    for (;;) {
        Result<net::Conn> opened = net::Conn::try_connect(opt.host, opt.port);
        if (!opened) return std::move(opened).error();
        c = std::move(*opened);
        MAPDEMO_TRY(c.try_send(net::MsgType::Hello, 0, hello));
        Result<net::Frame> answer = c.try_recv({net::MsgType::HelloAck, net::MsgType::Error});
        if (answer || !answer.error().peer_closed || net::now_ns() >= give_up) return answer;
        c.close();
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
    }
}

// A's HelloAck to this build's Hello: ok, or the Error a player would see
// (this build is too old or too new for A, or names its fields differently).
static Status check_ack(const net::Frame& answer) {
    if (answer.type == net::MsgType::Error) return Error{"A refused the handshake: " + answer.payload};
    const XSchemaAckResult r = handshake::read_client_ack(answer.payload);
    if (r) return {};
    if (r.status == XSchemaAckResult::Status::rejected)
        return Error{std::string("A does not serve this client's schema (") + handshake::client_root_name(r.root_type_id) +
                     ": " + to_string(r.verdict) + "); this client needs an update"};
    return Error{"bad HelloAck from A: " + r.message};
}

Session::Session(const Options& options) : opt_(options), next_request_id_(options.first_request_id) {}

Session::~Session() = default;

Status Session::connect() {
    Result<net::Frame> ok = connect_hello(conn_, opt_, handshake::client_hello(hello_label()));
    if (!ok) return std::move(ok).error();
    MAPDEMO_TRY(check_ack(*ok));
    checks_.pass("handshake");
    checks_.note("handshake", "schema v" + std::to_string(MAPDEMO_SCHEMA_VERSION) + " accepted");

    Result<net::Frame> cat = conn_.try_recv({net::MsgType::Catalog, net::MsgType::Error});
    if (!cat) return std::move(cat).error();
    if (cat->type == net::MsgType::Error) return Error{"A sent Error instead of Catalog: " + cat->payload};
    metrics::Stopwatch sw;
    XResult<XUntypedBuffer> buf = XUntypedBuffer::try_load_verified<MapCatalog>(cat->payload, cap_catalog());
    if (!buf) return xbuffer_error(buf.error());
    rec_.add("c.catalog_load_us", sw.us());
    catalog_.emplace(std::move(*buf));
    catalog_root_ = &catalog_->root<MapCatalog>();

    // Catalog content (structure is already verified; these are business checks).
    const MapCatalog& c = *catalog_root_;
    std::string why;
    if (c.scenes.size() != 1) why = "scene count " + std::to_string(c.scenes.size());
    else if (c.scenes[0].id != kSceneId) why = "scene id " + std::to_string(c.scenes[0].id);
    else if (!rules::rect_is_legal(c.scenes[0].bounds, scene_bounds())) why = "scene bounds not legal";
    else if (c.sites.size() != kSiteCount) why = "site count " + std::to_string(c.sites.size());
    else {
        for (const SiteData& s : c.sites) {
            if (s.scene_id != kSceneId || !rules::contains(c.scenes[0].bounds, s.pos) || s.name.view().empty()) {
                why = "site " + std::to_string(s.id) + " invalid";
                break;
            }
        }
    }
    if (why.empty()) {
        scene_ = c.scenes[0].bounds;
        checks_.pass("catalog");
        checks_.note("catalog", "scenes=1 sites=" + std::to_string(c.sites.size()) + " wire_bytes=" + std::to_string(cat->payload.size()));
    } else {
        checks_.fail("catalog", why);
    }

    if (opt_.events != Options::kEventsOff) MAPDEMO_TRY(subscribe());

    MAPDEMO_TRY(conn_.try_set_nonblocking(true));
    if (!opt_.csv_dir.empty()) {
        snap_csv_open_ = snap_csv_.open(join_path(opt_.csv_dir, "client_snapshots.csv"), kSnapshotCsvHeader);
        if (!snap_csv_open_) return Error{"cannot write client_snapshots.csv in " + opt_.csv_dir};
        if (opt_.events != Options::kEventsOff) {
            events_csv_open_ = events_csv_.open(join_path(opt_.csv_dir, "client_events.csv"), kEventsCsvHeader);
            if (!events_csv_open_) return Error{"cannot write client_events.csv in " + opt_.csv_dir};
        }
        if (opt_.edits != 0) {
            edits_csv_open_ = edits_csv_.open(join_path(opt_.csv_dir, "client_edits.csv"), kEditsCsvHeader) &&
                              forwards_csv_.open(join_path(opt_.csv_dir, "client_forwards.csv"), kForwardsCsvHeader);
            if (!edits_csv_open_) return Error{"cannot write client_edits.csv / client_forwards.csv in " + opt_.csv_dir};
        }
    }
    return {};
}

// Subscribe (still blocking, before the first ViewReq): the client names its
// event encoding and the dictionary version it holds; A refuses a dictionary
// encoding when its own dictionary has another id.
Status Session::subscribe() {
    std::uint32_t dict_id = 0;
    if (codec::event_mode_uses_dictionary(opt_.events) || !opt_.events_dict.empty()) {
        Result<std::string> dict = codec::load_event_dictionary(opt_.events_dict, &dict_id);
        if (!dict) return std::move(dict).error();
        MAPDEMO_TRY(events_dec_.set_dictionary(*dict));
    }
    MAPDEMO_TRY(conn_.try_send(net::MsgType::Subscribe, 0, codec::subscribe_payload(dict_id), opt_.events));
    Result<net::Frame> ok = conn_.try_recv({net::MsgType::SubscribeOk, net::MsgType::Error});
    if (!ok) return std::move(ok).error();
    if (ok->type == net::MsgType::Error) return Error{"A refused the event subscription: " + ok->payload};
    checks_.pass("events_subscribed");
    checks_.note("events_subscribed", std::string("mode=") + codec::event_mode_name(opt_.events) +
                                          " dictionary=" + std::to_string(dict_id));
    return {};
}

// One Events frame: decode, verify every UnitEvent wire, check its content
// and log the digest of the wires (compared with A's a_events.csv).
Status Session::on_events(net::Frame& frame) {
    if (opt_.events == Options::kEventsOff) return Error{"Events frame without a subscription"};
    const std::optional<codec::EventEncoding> enc = codec::parse_event_flags(frame.flags);
    if (!enc || (opt_.events != codec::kEventCycle && frame.flags != opt_.events))
        return Error{"Events frame with encoding flags " + std::to_string(frame.flags) + " for mode " +
                     codec::event_mode_name(opt_.events)};
    const std::uint64_t tick = frame.correlation;
    event_part_ = (events_ != 0 && tick == last_event_tick_) ? event_part_ + 1 : 0;
    last_event_tick_ = tick;

    metrics::Stopwatch sw;
    MAPDEMO_TRY(events_dec_.decode(*enc, frame.payload, event_wires_));
    const double decode_us = sw.us();
    sw.restart();
    const bool reuse = opt_.buffers == BufferMode::Reuse;
    std::size_t wire_bytes = 0;
    std::string why;
    std::uint32_t prev_id = 0;
    for (std::size_t i = 0; i < event_wires_.size(); ++i) {
        const std::string_view w = event_wires_[i];
        wire_bytes += w.size();
        if (reuse && event_buf_) {
            XStatus r = event_buf_->try_reload_verified<UnitEvent>(std::as_bytes(std::span<const char>(w.data(), w.size())));
            if (!r) return Error{"events: " + r.error().message};
        } else {
            XResult<XUntypedBuffer> b =
                XUntypedBuffer::try_load_verified<UnitEvent>(std::as_bytes(std::span<const char>(w.data(), w.size())), cap_event());
            if (!b) return Error{"events: " + b.error().message};
            event_buf_.emplace(std::move(*b));
        }
        if (!opt_.check_on() || !why.empty()) continue;
        const UnitEvent& e = event_buf_->root<UnitEvent>();
        const std::string_view name = e.name.view();
        if (e.tick != tick) why = "tick " + std::to_string(e.tick) + " in a frame for tick " + std::to_string(tick);
        else if (e.unit_id % kEventIdModulo != 0) why = "unit " + std::to_string(e.unit_id) + " has no events";
        else if (i > 0 && e.unit_id <= prev_id) why = "unit ids not ascending";
        else if (e.hp < 50 || e.hp > 100) why = "hp " + std::to_string(e.hp);
        else if (static_cast<std::uint32_t>(e.behavior) > 2) why = "behavior out of range";
        else if (name.empty() || name.substr(0, 1) != "U") why = "name '" + std::string(name) + "'";
        else if (e.path.size() == 0 || e.next_waypoint >= e.path.size()) why = "path or next_waypoint";
        else if (!rules::contains(scene_bounds(), e.pos)) why = "position outside the scene";
        prev_id = e.unit_id;
    }
    if (!reuse) event_buf_.reset();
    const double verify_us = sw.us();
    rec_.add("c.event_decode_us", decode_us);
    rec_.add("c.event_verify_us", verify_us);
    rec_.add(std::string("c.event_net_bytes_per_event.") + codec::event_encoding_name(*enc),
             double(frame.payload.size()) / double(event_wires_.size()));
    MAPDEMO_TRY(events_raw_.encode(codec::EventEncoding::Raw, event_wires_, event_raw_));
    const std::uint64_t digest = checks::wire_digest(event_raw_);
    if (opt_.check_on()) {
        if (why.empty()) checks_.pass("event_content", event_wires_.size());
        else checks_.fail("event_content", "tick " + std::to_string(tick) + ": " + why);
    }
    ++event_frames_[static_cast<int>(*enc)];
    events_ += event_wires_.size();
    if (events_csv_open_) {
        char line[256];
        std::snprintf(line, sizeof line, "%" PRIu64 ",%" PRIu64 ",%s,%zu,%zu,%zu,%016" PRIx64 ",%.3f,%.3f,%d", tick,
                      event_part_, codec::event_encoding_name(*enc), event_wires_.size(), wire_bytes, frame.payload.size(),
                      digest, decode_us, verify_us, why.empty() ? 1 : 0);
        events_csv_.row(line);
    }
    if (reuse) conn_.recycle_rx(std::move(frame.payload));
    return {};
}

Status Session::send_view(const Rect& rect, net::ViewCategory category) {
    const bool reuse = opt_.buffers == BufferMode::Reuse;
    std::optional<XUntypedBuffer> fresh;
    std::optional<XUntypedBuffer>& req = reuse ? req_buf_ : fresh;
    if (req) req->reset<ViewRequest>();
    else req.emplace(XUntypedBuffer::create<ViewRequest>(256, cap_view_request()));
    ViewRequest& r = req->root<ViewRequest>();
    r.request_id = next_request_id_++;
    r.scene_id = kSceneId;
    r.rect = rect;
    std::string wire;
    if (reuse) {
        wire = conn_.take_tx_buffer();
        req->save_verified_into<ViewRequest>(wire);
    } else {
        wire = req->save_verified<ViewRequest>();
    }
    sent_request_id_ = r.request_id;
    sent_category_ = category;
    sent_encoding_ = opt_.cycle_encodings ? static_cast<codec::Encoding>(r.request_id % codec::kEncodingCount)
                                          : opt_.encoding;
    sent_rect_ = rect;
    const bool key = sent_encoding_ == codec::Encoding::Delta && need_key_;
    sent_flags_ = codec::view_flags(category, sent_encoding_, key);
    if (key) need_key_ = false;
    inflight_ = true;
    sent_ns_ = net::now_ns();
    MAPDEMO_TRY(conn_.try_enqueue(net::MsgType::ViewReq, sent_request_id_, std::move(wire), sent_flags_));
    MAPDEMO_TRY(conn_.try_flush());
    return {};
}

Status Session::pump(int timeout_ms) {
    net::PollItem p;
    p.fd = conn_.fd();
    p.want_read = true;
    p.want_write = conn_.want_write();
    Result<int> ready = net::try_poll(&p, 1, std::max(timeout_ms, 0));
    if (!ready) return std::move(ready).error();
    if (*ready <= 0) return {};
    if (conn_.want_write()) MAPDEMO_TRY(conn_.try_flush());
    if (!p.readable) return {};
    while (!bye_) {
        Result<std::optional<net::Frame>> got =
            opt_.edits != 0 ? conn_.try_recv_nowait({net::MsgType::ViewSnapshot, net::MsgType::Events, net::MsgType::EditAck,
                                                     net::MsgType::Forward, net::MsgType::Bye, net::MsgType::Error})
                            : conn_.try_recv_nowait({net::MsgType::ViewSnapshot, net::MsgType::Events, net::MsgType::Bye,
                                                     net::MsgType::Error});
        if (!got) return std::move(got).error();
        std::optional<net::Frame>& f = *got;
        if (!f) break;
        if (f->type == net::MsgType::Bye) {
            bye_ = true;
        } else if (f->type == net::MsgType::Events) {
            MAPDEMO_TRY(on_events(*f));
        } else if (f->type == net::MsgType::EditAck) {
            on_edit_ack(*f);
        } else if (f->type == net::MsgType::Forward) {
            MAPDEMO_TRY(on_forward(*f));
        } else if (f->type == net::MsgType::Error) {
            return Error{std::string(edit_inflight_ ? "A rejected a view request or the write-back: "
                                                    : "A rejected a view request: ") + f->payload};
        } else {
            double rtt = double(net::now_ns() - sent_ns_) / 1000.0;
            if (!inflight_) return Error{"ViewSnapshot without an outstanding request"};
            if (f->correlation != sent_request_id_ || f->flags != sent_flags_) {
                checks_.fail("correlation", "frame corr " + std::to_string(f->correlation) + " flags " +
                                                std::to_string(f->flags) + " for request " + std::to_string(sent_request_id_));
            } else {
                checks_.pass("correlation");
            }
            inflight_ = false;
            rec_.add("c.view_rtt_us", rtt);
            last_rtt_us_ = rtt;
            // Only one request is outstanding, so at most one snapshot is pending.
            pending_.emplace(Pending{std::move(*f), rtt, sent_category_, sent_encoding_, sent_rect_});
        }
    }
    return {};
}

Result<bool> Session::install_pending() {
    if (!pending_) return false;
    Pending p = std::move(*pending_);
    pending_.reset();

    const bool reuse = opt_.buffers == BufferMode::Reuse;
    // zstd: the declared size is checked against the snapshot cap before
    // anything is allocated; the result is an unverified XBuffer wire.
    double decompress_us = -1;
    const std::string* wire = &p.frame.payload;
    if (p.encoding == codec::Encoding::Zstd) {
        metrics::Stopwatch zw;
        MAPDEMO_TRY(unzstd_.decompress(p.frame.payload, kCapSnapshot, plain_));
        decompress_us = zw.us();
        wire = &plain_;
    }
    double destroy_us = -1;   // reuse, and delta: nothing is destroyed per snapshot
    Result<double> loaded = Error{""};
    if (p.encoding == codec::Encoding::Delta) {
        // An empty cursor takes only a key delta (A sends one first, and
        // after a KEY request).
        const bool key = delta_cursor_.empty();
        loaded = holder_.apply_delta(*wire, delta_cursor_);
        if (!loaded) {
            need_key_ = true;
            return Error{"delta rejected: " + loaded.error().message};
        }
        if (key) ++delta_keys_;
    } else {
        loaded = holder_.install(*wire, opt_.buffers, &destroy_us);
        need_key_ = true;   // a delta from A would not apply to this content
        delta_cursor_.clear();
    }
    if (!loaded) return std::move(loaded).error();
    const double load_us = *loaded;
    if (cur_.live) retire_current(destroy_us);

    rec_.add("c.load_us", load_us);
    last_load_us_ = load_us;
    const ViewSnapshot& s = holder_.view();
    cur_ = Record{};
    cur_.live = true;
    cur_.request_id = s.request_id;
    cur_.tick = s.tick;
    cur_.category = p.category;
    cur_.rect = p.rect;
    cur_.visible = s.units.size();
    cur_.wire_bytes = wire->size();
    cur_.net_bytes = p.frame.payload.size();
    cur_.encoding = p.encoding;
    cur_.rtt_us = p.rtt_us;
    cur_.load_us = load_us;
    cur_.decompress_us = decompress_us;
    rec_.add("c.snap_bytes", double(cur_.wire_bytes));
    rec_.add("c.snap_net_bytes", double(cur_.net_bytes));
    if (decompress_us >= 0) rec_.add("c.decompress_us", decompress_us);
    rec_.add("c.visible_count", double(cur_.visible));
    ++snapshots_;
    net_bytes_total_ += cur_.net_bytes;
    ++by_encoding_[static_cast<int>(p.encoding)];
    // Outside the timed region: digests (compared with A's log) and checks.
    cur_.digest = checks::snapshot_digest(s);
    cur_.wire_digest = checks::wire_digest(*wire);
    if (opt_.check_on()) check_snapshot(p.frame);
    if (reuse) conn_.recycle_rx(std::move(p.frame.payload));
    return true;
}

void Session::check_snapshot(const net::Frame& frame) {
    const ViewSnapshot& s = holder_.view();
    auto fail = [&](const char* name, const std::string& why) {
        checks_.fail(name, "request " + std::to_string(cur_.request_id) + ": " + why);
        cur_.check_ok = false;
    };
    if (s.request_id != frame.correlation) fail("snapshot_header", "request_id " + std::to_string(s.request_id));
    else if (s.scene_id != kSceneId) fail("snapshot_header", "scene_id " + std::to_string(s.scene_id));
    else checks_.pass("snapshot_header");

    checks::Result r = checks::snapshot_sanity(s, frame.correlation, cur_.rect);
    if (r.ok) checks_.pass("snapshot_sanity");
    else fail("snapshot_sanity", r.detail);

    switch (cur_.category) {
    case net::ViewCategory::Empty:
        if (s.units.size() == 0) checks_.pass("empty_view_is_empty");
        else fail("empty_view_is_empty", std::to_string(s.units.size()) + " units");
        break;
    case net::ViewCategory::FullScene:
        if (s.units.size() == 0) fail("full_view_nonempty", "0 units");
        else if (full_scene_visible_ && *full_scene_visible_ != s.units.size())
            fail("full_view_nonempty", "visible " + std::to_string(s.units.size()) + " != " + std::to_string(*full_scene_visible_));
        else {
            full_scene_visible_ = s.units.size();
            checks_.pass("full_view_nonempty");
        }
        break;
    case net::ViewCategory::Normal:
        break;
    }
}

// Write-back. The snapshot was checked as received (check_snapshot); the
// client then changes it in its own buffer, which grows as needed (a
// compact wire leaves no free space), and sends it with save_verified. A
// verifies it, compares the digest it computes with the one in the frame
// header, checks the fields and answers EditAck (or Error).
Status Session::maybe_edit() {
    if (opt_.edits == 0 || edit_inflight_ || holder_.empty() || cur_.category != net::ViewCategory::Normal) return {};
    if (++edit_counter_ % opt_.edits != 0) return {};

    EditRecord r;
    metrics::Stopwatch sw;
    r.what = apply_client_edit(holder_.edit(), edits_sent_ + 1);
    holder_.edited();
    // The held snapshot is no longer what A last sent: a delta against that
    // would patch the wrong bytes. The next request asks for a key delta.
    need_key_ = true;
    delta_cursor_.clear();
    r.edit_us = sw.us();
    const bool reuse = opt_.buffers == BufferMode::Reuse;
    std::string wire = reuse ? conn_.take_tx_buffer() : std::string();
    sw.restart();
    holder_.save_verified_into(wire);
    r.save_us = sw.us();
    const ViewSnapshot& edited = holder_.view();
    r.edit_id = edited.request_id;
    r.units = edited.units.size();
    r.wire_bytes = wire.size();
    r.digest = checks::snapshot_digest(edited);
    r.wire_digest = checks::wire_digest(wire);
    if (opt_.check_on()) {
        // The client holds itself to the rules A applies to a write-back.
        const checks::Result ok = checks::edit_sanity_of(edited);
        if (ok.ok) checks_.pass("edit_sanity");
        else checks_.fail("edit_sanity", "edit " + std::to_string(r.edit_id) + ": " + ok.detail);
    }
    if (wire.size() > net::kEditLimit)
        return Error{"write-back of " + std::to_string(wire.size()) + " bytes exceeds the Edit limit"};
    rec_.add("c.edit_us", r.edit_us);
    rec_.add("c.edit_save_us", r.save_us);
    rec_.add("c.edit_bytes", double(r.wire_bytes));
    edit_ = r;
    edit_inflight_ = true;
    edit_sent_ns_ = net::now_ns();
    ++edits_sent_;
    MAPDEMO_TRY(conn_.try_enqueue(net::MsgType::Edit, r.digest, std::move(wire), 0));
    MAPDEMO_TRY(conn_.try_flush());
    return {};
}

void Session::write_edit_row(bool acked, double rtt_us) {
    if (!edits_csv_open_) return;
    char rtt[32] = "";
    if (acked) std::snprintf(rtt, sizeof rtt, "%.3f", rtt_us);
    auto id = [](std::uint32_t v, char (&out)[16]) -> const char* {
        out[0] = '\0';
        if (v != EditSummary::kNone) std::snprintf(out, sizeof out, "%u", v);
        return out;
    };
    char erased[16], changed[16], renamed[16];
    char line[384];
    std::snprintf(line, sizeof line, "%" PRIu64 ",%zu,%zu,%016" PRIx64 ",%016" PRIx64 ",%.3f,%.3f,%s,%d,%s,%s,%u,%s",
                  edit_.edit_id, edit_.units, edit_.wire_bytes, edit_.digest, edit_.wire_digest, edit_.edit_us,
                  edit_.save_us, rtt, acked ? 1 : 0, id(edit_.what.erased_id, erased),
                  id(edit_.what.changed_id, changed), edit_.what.added_id, id(edit_.what.renamed_id, renamed));
    edits_csv_.row(line);
}

void Session::on_edit_ack(const net::Frame& frame) {
    if (!edit_inflight_ || frame.correlation != edit_.edit_id) {
        checks_.fail("edit_acked", "EditAck for " + std::to_string(frame.correlation) +
                                       (edit_inflight_ ? ", sent " + std::to_string(edit_.edit_id) : ", none sent"));
        return;
    }
    const double rtt = double(net::now_ns() - edit_sent_ns_) / 1000.0;
    rec_.add("c.edit_rtt_us", rtt);
    write_edit_row(true, rtt);
    edit_inflight_ = false;
    ++edits_acked_;
    checks_.pass("edit_acked");
}

// Another client's write-back, rebuilt by A: verified at the Edit limit,
// its digest compared with the one A put in the frame header, its fields
// checked with the rules A applied.
Status Session::on_forward(net::Frame& frame) {
    if (frame.flags != 0) return Error{"Forward frame with flags " + std::to_string(frame.flags)};
    const bool reuse = opt_.buffers == BufferMode::Reuse;
    metrics::Stopwatch sw;
    if (reuse && fwd_buf_) {
        XStatus r = fwd_buf_->try_reload_verified<ViewSnapshot>(frame.payload);
        if (!r) return Error{"forward: " + r.error().message};
    } else {
        XResult<XUntypedBuffer> b = XUntypedBuffer::try_load_verified<ViewSnapshot>(frame.payload, XUntypedBuffer::maximum_capacity(net::kEditLimit));
        if (!b) return Error{"forward: " + b.error().message};
        fwd_buf_.emplace(std::move(*b));
    }
    const double load_us = sw.us();
    rec_.add("c.forward_load_us", load_us);
    const ViewSnapshot& s = fwd_buf_->root<ViewSnapshot>();
    const std::uint64_t digest = checks::snapshot_digest(s);
    std::string why;
    if (digest != frame.correlation) why = "digest differs from A's";
    else if (checks::Result r = checks::edit_sanity_of(s); !r.ok) why = r.detail;
    if (opt_.check_on()) {
        if (why.empty()) checks_.pass("forward_received");
        else checks_.fail("forward_received", "edit " + std::to_string(s.request_id) + ": " + why);
    }
    ++forwards_;
    if (edits_csv_open_) {
        char line[256];
        std::snprintf(line, sizeof line, "%" PRIu64 ",%zu,%zu,%016" PRIx64 ",%016" PRIx64 ",%016" PRIx64 ",%.3f,%d",
                      std::uint64_t(s.request_id), std::size_t(s.units.size()), frame.payload.size(), digest,
                      frame.correlation, checks::wire_digest(frame.payload), load_us, why.empty() ? 1 : 0);
        forwards_csv_.row(line);
    }
    if (!reuse) fwd_buf_.reset();
    else conn_.recycle_rx(std::move(frame.payload));
    return {};
}

void Session::note_read_present(double us) {
    rec_.add("c.read_present_us", us);
    cur_.read_present_sum += us;
    ++cur_.read_present_n;
}

void Session::verify_direct_read() {
    if (holder_.empty()) return;
    const XUntypedBuffer& buf = holder_.buffer();
    const ViewSnapshot& s = holder_.view();
    std::uint64_t units = 0, names = 0;
    if (!checks::in_buffer(buf, &s, sizeof(ViewSnapshot))) {
        checks_.fail("direct_read", "snapshot root outside the live buffer");
        cur_.check_ok = false;
        return;
    }
    for (const VisibleUnit& u : s.units) {
        std::string_view name = u.name.view();
        bool ok_unit = checks::in_buffer(buf, &u, sizeof(VisibleUnit));
        bool ok_name = name.empty() || checks::in_buffer(buf, name.data(), name.size());
        if (!ok_unit || !ok_name) {
            checks_.fail("direct_read", "unit " + std::to_string(u.id) + (ok_unit ? " name" : " record") +
                                            " outside the live buffer");
            cur_.check_ok = false;
            return;
        }
        ++units;
        if (!name.empty()) ++names;
    }
    checks_.pass("direct_read");
    direct_units_ += units;
    direct_names_ += names;
    checks_.note("direct_read", "units_in_buffer=" + std::to_string(direct_units_) +
                                    " names_in_buffer=" + std::to_string(direct_names_));
}

void Session::retire_current(double destroy_us) {
    if (destroy_us >= 0) rec_.add("c.destroy_us", destroy_us);
    double rp = cur_.read_present_n ? cur_.read_present_sum / double(cur_.read_present_n) : 0.0;
    if (snap_csv_open_) {
        char destroy[32] = "";
        if (destroy_us >= 0) std::snprintf(destroy, sizeof destroy, "%.3f", destroy_us);
        char unzstd[32] = "";
        if (cur_.decompress_us >= 0) std::snprintf(unzstd, sizeof unzstd, "%.3f", cur_.decompress_us);
        char line[512];
        std::snprintf(line, sizeof line,
                      "%" PRIu64 ",%" PRIu64 ",%s,%zu,%zu,%016" PRIx64 ",%.3f,%.3f,%.3f,%s,%d,%s,%zu,%016" PRIx64 ",%s",
                      cur_.request_id, cur_.tick, category_name(cur_.category), cur_.visible, cur_.wire_bytes,
                      cur_.digest, cur_.rtt_us, cur_.load_us, rp, destroy, cur_.check_ok ? 1 : 0,
                      codec::encoding_name(cur_.encoding), cur_.net_bytes, cur_.wire_digest, unzstd);
        snap_csv_.row(line);
    }
    cur_.live = false;
}

Result<bool> Session::finish() {
    if (cur_.live) {
        const double destroy_us = holder_.clear();
        retire_current(opt_.buffers == BufferMode::Reuse ? -1.0 : destroy_us);
    }
    if (edit_inflight_) {   // sent after A stopped reading: logged unacknowledged
        write_edit_row(false, 0);
        edit_inflight_ = false;
    }
    if (opt_.check_on()) {
        if (snapshots_ == 0) checks_.fail("snapshots_received", "no snapshot received");
        else {
            checks_.pass("snapshots_received", snapshots_);
            checks_.note("snapshots_received", "count=" + std::to_string(snapshots_) +
                                                   " dense=" + std::to_string(by_encoding_[0]) +
                                                   " compact=" + std::to_string(by_encoding_[1]) +
                                                   " zstd=" + std::to_string(by_encoding_[2]) +
                                                   " delta=" + std::to_string(by_encoding_[int(codec::Encoding::Delta)]) +
                                                   " delta_keys=" + std::to_string(delta_keys_));
        }
        if (opt_.edits != 0) {
            const std::string detail = "sent=" + std::to_string(edits_sent_) + " acked=" + std::to_string(edits_acked_) +
                                       " forwards_received=" + std::to_string(forwards_);
            if (edits_acked_ == 0) checks_.fail("edits", "no write-back acknowledged (" + detail + ")");
            else {
                checks_.pass("edits", edits_acked_);
                checks_.note("edits", detail);
            }
        }
        if (opt_.events != Options::kEventsOff) {
            const std::string detail = "frames raw=" + std::to_string(event_frames_[0]) + " zstd=" +
                                       std::to_string(event_frames_[1]) + " zdict=" + std::to_string(event_frames_[2]) +
                                       " batch=" + std::to_string(event_frames_[3]) + " events=" + std::to_string(events_);
            if (events_ == 0) checks_.fail("events_received", "no event received");
            else {
                checks_.pass("events_received", events_);
                checks_.note("events_received", detail);
            }
        }
    }
    bool ok = checks_.all_ok();
    if (!opt_.csv_dir.empty()) {
        if (!rec_.write_csv(join_path(opt_.csv_dir, "client_metrics.csv")))
            return Error{"cannot write client_metrics.csv in " + opt_.csv_dir};
        if (!checks_.write_csv(join_path(opt_.csv_dir, "client_checks.csv")))
            return Error{"cannot write client_checks.csv in " + opt_.csv_dir};
    }
    return ok;
}

// ---- headless sampler -----------------------------------------------------------

// Normal views sweep the scene in a serpentine of 1024x768 rects.
static Rect route_rect(std::uint64_t k, const Rect& scene) {
    const float step_x = 256.0f, step_y = 384.0f;
    const float span_x = (scene.max.x - scene.min.x) - kViewWidth;
    const float span_y = (scene.max.y - scene.min.y) - kViewHeight;
    const std::uint64_t cols = std::uint64_t(span_x / step_x) + 1;
    const std::uint64_t rows = std::uint64_t(span_y / step_y) + 1;
    const std::uint64_t i = k % (cols * rows);
    const std::uint64_t row = i / cols;
    std::uint64_t col = i % cols;
    if (row % 2 == 1) col = cols - 1 - col;
    Rect r;
    r.min = Point{scene.min.x + float(col) * step_x, scene.min.y + float(row) * step_y};
    r.max = Point{r.min.x + kViewWidth, r.min.y + kViewHeight};
    return clamp_view(r, scene);
}

Result<int> run_headless(const Options& opt) {
    Session s(opt);
    MAPDEMO_TRY(s.connect());
    std::fprintf(stdout, "client: connected to %s:%u, catalog %u sites, sampling at %.0f Hz (8 normal / 1 full / 1 empty), "
                         "encoding %s\n",
                 opt.host.c_str(), unsigned(opt.port), unsigned(s.catalog().sites.size()), kViewRequestHz,
                 opt.cycle_encodings ? "cycle" : codec::encoding_name(opt.encoding));
    std::fflush(stdout);

    const std::uint64_t period_ns = std::uint64_t(1e9 / kViewRequestHz);
    std::uint64_t next_due = net::now_ns();
    std::uint64_t next_print = next_due + 1000000000ull;
    std::uint64_t seq = 0, normal_seq = 0;
    std::uint64_t per_cat[3] = {0, 0, 0};
    std::vector<DrawItem> items;
    std::uint64_t sink = 0;

    while (!s.bye()) {
        std::uint64_t now = net::now_ns();
        int timeout_ms = 100;
        if (s.can_request()) timeout_ms = now >= next_due ? 0 : int((next_due - now) / 1000000) + 1;
        MAPDEMO_TRY(s.pump(timeout_ms));

        Result<bool> installed = s.install_pending();
        if (!installed) return std::move(installed).error();
        if (*installed) {
            const Rect cam = s.holder_request_rect();
            metrics::Stopwatch sw;
            build_draw_items(s.holder().view(), cam, items);
            // Labels read names straight from the buffer (window client: id % 100 == 0 shown).
            for (const VisibleUnit& u : s.holder().view().units)
                if (u.id % kEventIdModulo == 0) sink += u.name.view().size() + std::uint64_t(u.hp);
            s.note_read_present(sw.us());
            if (opt.check_on()) s.verify_direct_read();
            MAPDEMO_TRY(s.maybe_edit());
        }
        if (s.bye()) break;

        now = net::now_ns();
        if (s.can_request() && now >= next_due) {
            std::uint64_t slot = seq++ % 10;
            net::ViewCategory cat = slot < 8 ? net::ViewCategory::Normal
                                  : slot == 8 ? net::ViewCategory::FullScene
                                              : net::ViewCategory::Empty;
            Rect r = cat == net::ViewCategory::Normal ? route_rect(normal_seq++, s.scene())
                   : cat == net::ViewCategory::FullScene ? s.scene()
                                                          : empty_probe_rect();
            ++per_cat[static_cast<int>(cat)];
            MAPDEMO_TRY(s.send_view(r, cat));
            next_due += period_ns;
            if (next_due < now) next_due = now + period_ns;   // behind: do not burst
        }
        if (now >= next_print) {
            next_print += 1000000000ull;
            const ViewSnapshot* v = s.holder().empty() ? nullptr : &s.holder().view();
            std::fprintf(stdout, "client snaps=%" PRIu64 " tick=%" PRIu64 " visible=%zu snap_bytes=%zu net_bytes=%zu (%s) "
                                 "view_rtt_us=%.0f load_us=%.1f net_total=%" PRIu64 "\n",
                         s.snapshots(), v ? std::uint64_t(v->tick) : 0, v ? std::size_t(v->units.size()) : 0,
                         s.last_wire_bytes(), s.last_net_bytes(), codec::encoding_name(s.last_encoding()),
                         s.last_rtt_us(), s.last_load_us(), s.net_bytes_total());
            std::fflush(stdout);
        }
    }
    if (opt.check_on()) {
        // Every category must really have gone through the path (requirements section 5).
        bool all = per_cat[0] && per_cat[1] && per_cat[2];
        std::string detail = "normal=" + std::to_string(per_cat[0]) + " full=" + std::to_string(per_cat[1]) +
                             " empty=" + std::to_string(per_cat[2]);
        if (all) {
            s.checks().pass("categories_sampled");
            s.checks().note("categories_sampled", detail);
        } else {
            s.checks().fail("categories_sampled", detail);
        }
    }
    Result<bool> ok = s.finish();
    if (!ok) return std::move(ok).error();
    s.recorder().print_line(stdout, {"c.view_rtt_us", "c.load_us", "c.decompress_us", "c.read_present_us",
                                     "c.destroy_us", "c.snap_bytes", "c.snap_net_bytes", "c.visible_count"});
    if (opt.edits != 0)
        s.recorder().print_line(stdout, {"c.edit_us", "c.edit_save_us", "c.edit_bytes", "c.edit_rtt_us", "c.forward_load_us"});
    s.checks().print(stdout);
    std::fprintf(stdout, "client: Bye received after %" PRIu64 " snapshots, %" PRIu64 " bytes (%" PRIu64 ")\n", s.snapshots(),
                 s.net_bytes_total(), sink % 2);
    return *ok ? 0 : 1;
}

// ---- --evil probe -------------------------------------------------------------

namespace {

enum class Outcome { Frame, Closed, Timeout };

struct Awaited {
    Outcome outcome = Outcome::Timeout;
    net::Frame frame;
    std::string detail;
};

// A frame, or Closed with the error that ended the connection, or Timeout.
Awaited await_frame(net::Conn& c, int timeout_ms) {
    Awaited a;
    std::uint64_t deadline = net::now_ns() + std::uint64_t(timeout_ms) * 1000000ull;
    Status read = [&]() -> Status {
        MAPDEMO_TRY(c.try_set_nonblocking(true));
        for (;;) {
            if (c.want_write()) MAPDEMO_TRY(c.try_flush());
            Result<std::optional<net::Frame>> f = c.try_recv_nowait(
                {net::MsgType::ViewSnapshot, net::MsgType::Error, net::MsgType::Bye, net::MsgType::Catalog, net::MsgType::HelloAck,
                 net::MsgType::SubscribeOk, net::MsgType::Events, net::MsgType::EditAck, net::MsgType::Forward});
            if (!f) return std::move(f).error();
            if (*f) {
                a.outcome = Outcome::Frame;
                a.frame = std::move(**f);
                return {};
            }
            std::uint64_t now = net::now_ns();
            if (now >= deadline) return {};
            net::PollItem p;
            p.fd = c.fd();
            p.want_read = true;
            MAPDEMO_TRY(net::try_poll(&p, 1, int((deadline - now) / 1000000) + 1));
        }
    }();
    if (!read) {
        a.outcome = Outcome::Closed;
        a.detail = read.error().message;
    }
    return a;
}

Status handshake(net::Conn& c, const Options& opt) {
    Result<net::Frame> ok = connect_hello(c, opt, handshake::client_hello(hello_label()));
    if (!ok) return std::move(ok).error();
    MAPDEMO_TRY(check_ack(*ok));
    MAPDEMO_TRY(c.try_recv({net::MsgType::Catalog}));
    return {};
}

std::string view_request_wire(std::uint64_t id, const Rect& r) {
    XUntypedBuffer req = XUntypedBuffer::create<ViewRequest>(256, cap_view_request());
    ViewRequest& v = req.root<ViewRequest>();
    v.request_id = id;
    v.scene_id = kSceneId;
    v.rect = r;
    return req.save_verified<ViewRequest>();
}

// Expect A to answer Error or to close the connection; anything else fails.
// masks: digests written as "<digest>" in the note (a snapshot's digest
// depends on the tick A served it at; notes are compared across targets).
bool expect_rejected(CheckLog& log, const char* name, const char* what, net::Conn& c,
                     std::initializer_list<std::uint64_t> masks = {}) {
    Awaited a = await_frame(c, 5000);
    std::string result;
    bool ok = false;
    if (a.outcome == Outcome::Closed) {
        ok = true;
        result = "connection closed (" + a.detail + ")";
    } else if (a.outcome == Outcome::Timeout) {
        result = "no answer within 5 s";
    } else if (a.frame.type == net::MsgType::Error) {
        ok = true;
        result = "Error: " + a.frame.payload;
    } else {
        result = std::string("unexpected ") + net::type_name(a.frame.type);
    }
    std::fprintf(stdout, "evil: %-40s -> %s %s\n", what, ok ? "rejected," : "NOT rejected,", result.c_str());
    if (ok) {
        for (const std::uint64_t m : masks) {
            char hex[17];
            std::snprintf(hex, sizeof hex, "%016" PRIx64, m);
            for (std::size_t at; (at = result.find(hex)) != std::string::npos;) result.replace(at, 16, "<digest>");
        }
        log.pass(name);
        log.note(name, result);
    } else {
        log.fail(name, result);
    }
    return ok;
}

void log_outcome(CheckLog& log, const char* name, const char* what, bool ok, const std::string& result) {
    std::fprintf(stdout, "evil: %-40s -> %s %s\n", what, ok ? "rejected," : "NOT rejected,", result.c_str());
    if (ok) {
        log.pass(name);
        log.note(name, result);
    } else {
        log.fail(name, result);
    }
}

// A Hello whose ViewSnapshot is `Snapshot` (the other root types as in this
// build): A's HelloAck must refuse ViewSnapshot with `want`, and A must then
// close the connection without sending anything else.
template <typename Snapshot>
void expect_hello_refused(CheckLog& log, const char* name, const char* what, const Options& opt, XSchemaVerdict want) {
    net::Conn c;
    const std::string hello = make_schema_hello<MapCatalog, ViewRequest, Snapshot, UnitEvent>("mapdemo_client --evil");
    Result<net::Frame> answer = connect_hello(c, opt, hello);
    std::string result;
    bool ok = false;
    if (!answer) {
        result = "no HelloAck: " + answer.error().message;
    } else if (answer->type != net::MsgType::HelloAck) {
        result = std::string("got ") + net::type_name(answer->type) + " " + answer->payload;
    } else {
        const XSchemaAckResult r = read_schema_ack<MapCatalog, ViewRequest, Snapshot, UnitEvent>(answer->payload);
        if (r) {
            result = "accepted";
        } else if (r.status != XSchemaAckResult::Status::rejected) {
            result = "bad HelloAck: " + r.message;
        } else if (r.root_type_id != wire_root_type_id_v<Snapshot>() || r.verdict != want) {
            result = std::string("HelloAck refused ") + handshake::client_root_name(r.root_type_id) + " with " +
                     to_string(r.verdict);
        } else {
            Awaited a = await_frame(c, 5000);
            result = std::string("HelloAck ViewSnapshot ") + to_string(r.verdict);
            if (a.outcome == Outcome::Closed) {
                ok = true;
                result += ", connection closed";
            } else {
                result += a.outcome == Outcome::Timeout ? ", but the connection stayed open"
                                                        : std::string(", then ") + net::type_name(a.frame.type);
            }
        }
    }
    log_outcome(log, name, what, ok, result);
}

} // namespace

Result<int> run_evil(const Options& opt) {
    CheckLog log;
    metrics::Recorder rec("c");
    std::string snap_row;
    const Rect normal{{0.0f, 0.0f}, {kViewWidth, kViewHeight}};

    {   // (1) truncated ViewRequest wire
        net::Conn c;
        MAPDEMO_TRY(handshake(c, opt));
        std::string wire = view_request_wire(1, normal);
        wire.pop_back();
        MAPDEMO_TRY(c.try_send(net::MsgType::ViewReq, 1, wire, static_cast<std::uint16_t>(net::ViewCategory::Normal)));
        expect_rejected(log, "evil_truncated", "truncated ViewRequest wire (-1 byte)", c);
    }
    {   // (2) wrong schema: a ViewSnapshot wire sent as ViewReq
        net::Conn c;
        MAPDEMO_TRY(handshake(c, opt));
        XUntypedBuffer snap = XUntypedBuffer::create<ViewSnapshot>(512, cap_snapshot());
        ViewSnapshot& v = snap.root<ViewSnapshot>();
        v.request_id = 2;
        v.scene_id = kSceneId;
        v.rect = normal;
        std::string wire = snap.save_verified<ViewSnapshot>();
        MAPDEMO_TRY(c.try_send(net::MsgType::ViewReq, 2, wire, static_cast<std::uint16_t>(net::ViewCategory::Normal)));
        expect_rejected(log, "evil_wrong_schema", "ViewSnapshot wire sent as ViewReq", c);
    }
    {   // (3) header declaring a 1 GiB ViewReq payload, no payload follows
        net::Conn c;
        MAPDEMO_TRY(handshake(c, opt));
        net::FrameHeader h{};
        h.magic = net::kMagic;
        h.type = static_cast<std::uint16_t>(net::MsgType::ViewReq);
        h.flags = 0;
        h.length = std::uint32_t(1) << 30;
        h.reserved = 0;
        h.correlation = 3;
        MAPDEMO_TRY(c.try_send_raw(std::string_view(reinterpret_cast<const char*>(&h), sizeof h)));
        expect_rejected(log, "evil_oversize_header", "header declaring a 1 GiB ViewReq", c);
    }
    {   // (5) an encoding A does not know (3 is reserved)
        net::Conn c;
        MAPDEMO_TRY(handshake(c, opt));
        MAPDEMO_TRY(c.try_send(net::MsgType::ViewReq, 8, view_request_wire(8, normal),
                               static_cast<std::uint16_t>(static_cast<unsigned>(net::ViewCategory::Normal) | (3u << 8))));
        expect_rejected(log, "evil_unknown_encoding", "ViewReq asking for encoding 3", c);
    }
    {   // (6) a reserved flag bit
        net::Conn c;
        MAPDEMO_TRY(handshake(c, opt));
        MAPDEMO_TRY(c.try_send(net::MsgType::ViewReq, 9, view_request_wire(9, normal),
                               static_cast<std::uint16_t>(codec::view_flags(net::ViewCategory::Normal, codec::Encoding::Compact) | 0x1000u)));
        expect_rejected(log, "evil_reserved_flag", "ViewReq with reserved flag bit 12", c);
    }
    {   // (7)-(9) Subscribe: a dictionary version A does not hold, the wrong
        // UnitEvent schema, an unknown event encoding. A answers Error each time.
        std::uint32_t id = 0;
        Result<std::string> dict = codec::load_event_dictionary(std::string(), &id);
        const std::uint32_t other = dict ? id + 1 : 999;
        const auto zdict = static_cast<std::uint16_t>(codec::EventEncoding::Dict);
        net::Conn c7;
        MAPDEMO_TRY(handshake(c7, opt));
        MAPDEMO_TRY(c7.try_send(net::MsgType::Subscribe, 0, codec::subscribe_payload(other), zdict));
        expect_rejected(log, "evil_subscribe_dict_version", "Subscribe holding another dictionary version", c7);
        net::Conn c8;
        MAPDEMO_TRY(handshake(c8, opt));
        std::string wrong = codec::subscribe_payload(0);
        wrong[3] = static_cast<char>(wrong[3] ^ 1);
        MAPDEMO_TRY(c8.try_send(net::MsgType::Subscribe, 0, wrong, static_cast<std::uint16_t>(codec::EventEncoding::Raw)));
        expect_rejected(log, "evil_subscribe_schema", "Subscribe with another UnitEvent schema", c8);
        net::Conn c9;
        MAPDEMO_TRY(handshake(c9, opt));
        MAPDEMO_TRY(c9.try_send(net::MsgType::Subscribe, 0, codec::subscribe_payload(0), 7));
        expect_rejected(log, "evil_subscribe_encoding", "Subscribe asking for event encoding 7", c9);
    }
    // (10) to (12): the handshake. A build whose field names differ from the
    // version they lay out, a build of another generation (a layout A's
    // family does not have), and a Hello that is not a schema hello at all.
    expect_hello_refused<probe::RenamedViewSnapshot>(log, "evil_hello_renamed",
                                                     "Hello: version-1 layout, renamed field (hp -> health)", opt,
                                                     XSchemaVerdict::reject_names);
    expect_hello_refused<probe::FutureViewSnapshot>(log, "evil_hello_unknown", "Hello: a ViewSnapshot of another generation",
                                                    opt, XSchemaVerdict::reject_unknown);
    {
        net::Conn c;
        Result<net::Frame> answer = connect_hello(c, opt, "not a schema hello");
        const bool ok = answer && answer->type == net::MsgType::Error;
        log_outcome(log, "evil_hello_junk", "Hello: not a schema hello", ok,
                    !answer ? "no answer: " + answer.error().message
                            : std::string(net::type_name(answer->type)) + ": " + answer->payload);
    }
    {   // (13) to (15): write-back. One connection: a snapshot is requested
        // and changed like a normal --edits client does, then sent back
        // three ways A must refuse with Error (the structure, the digest in
        // the frame header, the field rules), then once as it is: A must
        // still accept it on the same connection.
        net::Conn c;
        MAPDEMO_TRY(handshake(c, opt));
        MAPDEMO_TRY(c.try_send(net::MsgType::ViewReq, 10, view_request_wire(10, normal),
                               static_cast<std::uint16_t>(net::ViewCategory::Normal)));
        Awaited a = await_frame(c, 5000);
        std::string why;
        std::optional<XUntypedBuffer> snap;
        if (a.outcome != Outcome::Frame) why = a.outcome == Outcome::Closed ? "closed: " + a.detail : "no snapshot within 5 s";
        else if (a.frame.type != net::MsgType::ViewSnapshot) why = std::string("got ") + net::type_name(a.frame.type);
        else {
            XResult<XUntypedBuffer> b = XUntypedBuffer::try_load_verified<ViewSnapshot>(a.frame.payload, cap_snapshot());
            if (!b) why = "load_verified: " + b.error().message;
            else snap.emplace(std::move(*b));
        }
        if (!why.empty()) {
            log.fail("evil_edit_setup", why);
        } else {
            apply_client_edit(snap->root<ViewSnapshot>(), 1);
            const std::string good = snap->save_verified<ViewSnapshot>();
            const std::uint64_t digest = checks::snapshot_digest(snap->root<ViewSnapshot>());
            std::string truncated = good;
            truncated.pop_back();
            MAPDEMO_TRY(c.try_send(net::MsgType::Edit, digest, truncated, 0));
            expect_rejected(log, "evil_edit_truncated", "Edit: truncated wire (-1 byte)", c);
            MAPDEMO_TRY(c.try_send(net::MsgType::Edit, digest ^ 1u, good, 0));
            expect_rejected(log, "evil_edit_digest", "Edit: header digest is not its content's", c, {digest, digest ^ 1u});
            // A sound wire with its own digest, but a unit outside the rect.
            XResult<XUntypedBuffer> moved = XUntypedBuffer::try_load_verified<ViewSnapshot>(good, cap_snapshot());
            if (!moved) return Error{"evil: reload of the edit: " + moved.error().message};
            ViewSnapshot& m = moved->root<ViewSnapshot>();
            m.units[0].pos = Point{m.rect.max.x + 1.0f, m.rect.min.y};
            MAPDEMO_TRY(c.try_send(net::MsgType::Edit, checks::snapshot_digest(m), moved->save_verified<ViewSnapshot>(), 0));
            expect_rejected(log, "evil_edit_outside", "Edit: a unit moved outside its rect", c);
            MAPDEMO_TRY(c.try_send(net::MsgType::Edit, digest, good, 0));
            Awaited ack = await_frame(c, 5000);
            if (ack.outcome != Outcome::Frame) why = ack.outcome == Outcome::Closed ? "closed: " + ack.detail : "no answer within 5 s";
            else if (ack.frame.type != net::MsgType::EditAck) why = std::string("got ") + net::type_name(ack.frame.type) + " " + ack.frame.payload;
            else if (ack.frame.correlation != 10) why = "EditAck for " + std::to_string(ack.frame.correlation);
            std::fprintf(stdout, "evil: %-40s -> %s\n", "same connection: the sound write-back", why.empty() ? "acknowledged" : why.c_str());
            if (why.empty()) {
                log.pass("evil_edit_recovers");
                log.note("evil_edit_recovers", "edit of snapshot 10 acknowledged");
                std::fprintf(stdout, "evil: %-40s -> acknowledged (%zu B)\n", "Edit: the same edit, unchanged", good.size());
            } else {
                log.fail("evil_edit_recovers", why);
            }
        }
    }
    {   // (4) one connection: valid request, truncated wire, valid request.
        // With --buffers reuse, A's per-client request buffer is left empty
        // by the rejected reload and must be refilled by the next one.
        net::Conn c;
        MAPDEMO_TRY(handshake(c, opt));
        // "" when A answered with a sound snapshot, else what went wrong.
        auto served = [&](std::uint64_t id) -> Result<std::string> {
            MAPDEMO_TRY(c.try_send(net::MsgType::ViewReq, id, view_request_wire(id, normal),
                                   static_cast<std::uint16_t>(net::ViewCategory::Normal)));
            Awaited a = await_frame(c, 5000);
            if (a.outcome != Outcome::Frame)
                return std::string(a.outcome == Outcome::Closed ? "closed: " + a.detail : "no answer within 5 s");
            if (a.frame.type != net::MsgType::ViewSnapshot) return std::string("got ") + net::type_name(a.frame.type) + " " + a.frame.payload;
            if (a.frame.correlation != id) return "correlation " + std::to_string(a.frame.correlation);
            XResult<XUntypedBuffer> b = XUntypedBuffer::try_load_verified<ViewSnapshot>(a.frame.payload, cap_snapshot());
            if (!b) return "load_verified: " + b.error().message;
            checks::Result r = checks::snapshot_sanity(b->root<ViewSnapshot>(), id, normal);
            return r.ok ? std::string() : r.detail;
        };
        Result<std::string> why = served(5);
        if (!why) return std::move(why).error();
        if (why->empty()) {
            std::string bad = view_request_wire(6, normal);
            bad.pop_back();
            MAPDEMO_TRY(c.try_send(net::MsgType::ViewReq, 6, bad, static_cast<std::uint16_t>(net::ViewCategory::Normal)));
            if (!expect_rejected(log, "evil_same_conn_rejected", "same connection: truncated wire", c)) *why = "not rejected";
        }
        if (why->empty()) {
            why = served(7);
            if (!why) return std::move(why).error();
        }
        std::fprintf(stdout, "evil: %-40s -> %s\n", "same connection: valid request after it",
                     why->empty() ? "answered" : why->c_str());
        if (why->empty()) {
            log.pass("evil_same_conn_recovers");
            log.note("evil_same_conn_recovers", "requests 5 and 7 answered around rejected 6");
        } else {
            log.fail("evil_same_conn_recovers", *why);
        }
    }
    {   // A still serves a normal client. Its snapshot is logged like any other
        // (client_snapshots.csv) so it can be matched with A's a_snapshots.csv.
        net::Conn c;
        MAPDEMO_TRY(handshake(c, opt));
        const std::uint64_t sent = net::now_ns();
        MAPDEMO_TRY(c.try_send(net::MsgType::ViewReq, 4, view_request_wire(4, normal),
                               static_cast<std::uint16_t>(net::ViewCategory::Normal)));
        Awaited a = await_frame(c, 5000);
        const double rtt_us = double(net::now_ns() - sent) / 1000.0;
        std::string why;
        if (a.outcome != Outcome::Frame) why = a.outcome == Outcome::Closed ? "closed: " + a.detail : "no answer within 5 s";
        else if (a.frame.type != net::MsgType::ViewSnapshot) why = std::string("got ") + net::type_name(a.frame.type) + " " + a.frame.payload;
        else if (a.frame.correlation != 4) why = "correlation " + std::to_string(a.frame.correlation);
        else {
            metrics::Stopwatch sw;
            XResult<XUntypedBuffer> b = XUntypedBuffer::try_load_verified<ViewSnapshot>(a.frame.payload, cap_snapshot());
            const double load_us = sw.us();
            if (!b) {
                why = "load_verified: " + b.error().message;
            } else {
                const ViewSnapshot& v = b->root<ViewSnapshot>();
                checks::Result r = checks::snapshot_sanity(v, 4, normal);
                if (!r.ok) why = r.detail;
                rec.add("c.view_rtt_us", rtt_us);
                rec.add("c.load_us", load_us);
                rec.add("c.snap_bytes", double(a.frame.payload.size()));
                rec.add("c.visible_count", double(v.units.size()));
                char line[512];
                std::snprintf(line, sizeof line,
                              "%" PRIu64 ",%" PRIu64 ",normal,%zu,%zu,%016" PRIx64 ",%.3f,%.3f,0.000,0.000,%d,dense,%zu,%016" PRIx64 ",",
                              std::uint64_t(v.request_id), std::uint64_t(v.tick), std::size_t(v.units.size()),
                              a.frame.payload.size(), checks::snapshot_digest(v), rtt_us, load_us, r.ok ? 1 : 0,
                              a.frame.payload.size(), checks::wire_digest(a.frame.payload));
                snap_row = line;
            }
        }
        std::fprintf(stdout, "evil: %-40s -> %s\n", "normal request afterwards", why.empty() ? "answered" : why.c_str());
        if (why.empty()) {
            log.pass("evil_normal_after");
            log.note("evil_normal_after", "snapshot wire " + std::to_string(a.frame.payload.size()) + " B");
        } else {
            log.fail("evil_normal_after", why);
        }
    }
    if (!opt.csv_dir.empty()) {
        metrics::CsvFile snaps;
        bool ok = snaps.open(join_path(opt.csv_dir, "client_snapshots.csv"), kSnapshotCsvHeader);
        if (ok && !snap_row.empty()) snaps.row(snap_row);
        if (!ok || !log.write_csv(join_path(opt.csv_dir, "client_checks.csv")) ||
            !rec.write_csv(join_path(opt.csv_dir, "client_metrics.csv")))
            return Error{"cannot write client CSV files in " + opt.csv_dir};
    }
    log.print(stdout);
    return log.all_ok() ? 0 : 1;
}

} // namespace mapdemo::client
