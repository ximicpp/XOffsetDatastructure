// gs_client: a console game client for the game server demo (README
// "Clients"). The same source builds on Linux and macOS (POSIX socket) and
// on Windows (Winsock), with exceptions or without them (MSVC /EHs-c-, the
// way game engines build): the protocol is the client core
// (client_core.hpp), which throws nothing.
//
// One run: the handshake and the login with a ticket (signed with the
// gateway's secret file, as the demo's login service would), --commands
// commands chosen from the replica and sent one at a time, the connection
// dropped once with a command in flight (--resume-at) and the session
// resumed with its token, then a logout. Every command must get an answer.
// --replica-out DIR writes the replicas (player.bin, city.bin) for
// `gs_bot --check-replica DIR`, which compares them with the saves in Redis
// field by field. --release 1 plays the previous release (game_v1::Player).
//
// Exit status: 0 when every command ran and the resume worked, 1 otherwise,
// 2 for bad arguments.
#include "gs/client_core.hpp"
#include "gs/client_transport.hpp"

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <thread>

namespace gs {
namespace {

struct Options {
    std::string host = "127.0.0.1";
    std::uint16_t port = 7000;
    std::string secret_file;
    std::uint64_t player = 0;
    std::uint32_t commands = 100;
    std::uint32_t resume_at = 50;  // drop the connection with this command in flight (0: never)
    int release = 2;
    std::string replica_out;
    int timeout_s = 10;  // for the login, and for each answer
};

bool parse_host_port(const std::string& text, std::string& host, std::uint16_t& port) {
    const std::size_t colon = text.rfind(':');
    if (colon == std::string::npos || colon == 0) return false;
    const unsigned long p = std::strtoul(text.c_str() + colon + 1, nullptr, 10);
    if (p == 0 || p > 65535) return false;
    host = text.substr(0, colon);
    port = std::uint16_t(p);
    return true;
}

bool write_file(const std::string& path, const std::string& bytes) {
    FILE* f = std::fopen(path.c_str(), "wb");
    if (!f) return false;
    const bool ok = std::fwrite(bytes.data(), 1, bytes.size(), f) == bytes.size();
    return std::fclose(f) == 0 && ok;
}

template <typename PlayerT>
class Client {
public:
    Client(const Options& o, const Ticket& ticket) : o_(o), core_(counters_, label(o)) {
        core_.set_ticket(ticket);
        core_.on_done([this](const CommandDone& d) {
            ++outcomes_[std::size_t(d.outcome)];
            if (d.outcome == Outcome::refused)
                std::fprintf(stderr, "gs_client: command %u refused (%s)\n", d.seq, result_name(d.code));
        });
    }

    int run() {
        if (!core_.ok() || !writer_.ok()) {
            std::fprintf(stderr, "gs_client: cannot create the replicas: %s\n", core_.status().error().message.c_str());
            return 1;
        }
        if (!connect() || !pump_until([&] { return core_.ready(); })) {
            std::fprintf(stderr, "gs_client: no login within %d s\n", o_.timeout_s);
            return 1;
        }
        std::printf("gs_client: logged in as %llu on node %u (release %d)\n", ull(core_.player()), core_.node(), o_.release);
        bool resumed = false;
        for (std::uint32_t i = 1; i <= o_.commands; ++i) {
            std::string wire;
            if (XStatus s = choose(i, wire); !s) {
                std::fprintf(stderr, "gs_client: command %u not written: %s\n", i, s.error().message.c_str());
                return 1;
            }
            core_.send_command(wire, now_us(), i);
            if (i == o_.resume_at) {  // the connection drops before the answer is read
                flush();
                link_.close();
                core_.disconnected();
                std::printf("gs_client: connection dropped with command %u in flight; resuming\n", i);
                if (!connect() || !pump_until([&] { return core_.ready(); })) {
                    std::fprintf(stderr, "gs_client: the session did not resume\n");
                    return 1;
                }
                resumed = true;
            }
            if (!pump_until([&] { return !core_.in_flight(); })) {
                std::fprintf(stderr, "gs_client: no answer to command %u\n", i);
                return 1;
            }
        }
        core_.logout();
        flush();
        link_.close();

        const ReplicaSummary r = core_.summary();
        std::printf("gs_client: replica: \"%s\", gold %lld, farm level %d, alliance %llu, vip %s\n", r.name.c_str(),
                    static_cast<long long>(r.gold), r.farm, ull(r.alliance),
                    r.vip < 0 ? "not in this release" : std::to_string(r.vip).c_str());
        if (!o_.replica_out.empty()) {
            std::string p, c;
            if (XStatus s = core_.save_replicas(p, c); !s ||
                                                         !write_file(o_.replica_out + "/player.bin", p) ||
                                                         !write_file(o_.replica_out + "/city.bin", c)) {
                std::fprintf(stderr, "gs_client: cannot write the replicas to %s\n", o_.replica_out.c_str());
                return 1;
            }
        }
        const auto n = [&](Outcome o) { return ull(outcomes_[std::size_t(o)]); };
        std::printf("gs_client: %u commands: applied %llu, accepted %llu, duplicate %llu, ran (settled by last_seq) %llu, "
                    "refused %llu, timed out %llu; resent with the same seq %llu, with a new seq %llu; retry_later %llu\n",
                    o_.commands, n(Outcome::applied), n(Outcome::accepted), n(Outcome::duplicate), n(Outcome::handled),
                    n(Outcome::refused), n(Outcome::timed_out), ull(counters_.resent_same_seq), ull(counters_.resends),
                    ull(counters_.results[std::size_t(Result::retry_later)]));
        std::printf("gs_client: deltas: %llu key, %llu small (%.1f B avg); errors %llu\n", ull(counters_.key_deltas),
                    ull(counters_.small_deltas),
                    counters_.small_deltas ? double(counters_.small_delta_bytes) / double(counters_.small_deltas) : 0.0,
                    ull(counters_.errors));
        const std::uint64_t ran = outcomes_[std::size_t(Outcome::applied)] + outcomes_[std::size_t(Outcome::accepted)] +
                                  outcomes_[std::size_t(Outcome::duplicate)] + outcomes_[std::size_t(Outcome::handled)];
        const bool ok = ran == o_.commands && counters_.errors == 0 && (o_.resume_at == 0 || resumed);
        std::printf("%s\n", ok ? "OK" : "FAILED");
        return ok ? 0 : 1;
    }

private:
    static ClientOptions label(const Options& o) {
        ClientOptions c;
        c.label = o.release == 1 ? "gs_client-1.0" : "gs_client-2.0";
        return c;
    }
    static unsigned long long ull(std::uint64_t v) { return static_cast<unsigned long long>(v); }

    bool connect() {
        for (int attempt = 0; attempt < 20; ++attempt) {
            if (link_.connect(o_.host, o_.port, 2000)) {
                core_.connected(now_us());
                return flush();
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(100));
        }
        std::fprintf(stderr, "gs_client: cannot connect to %s:%u (%s)\n", o_.host.c_str(), unsigned(o_.port),
                     Transport::last_error().c_str());
        return false;
    }
    bool flush() {
        std::string& out = core_.output();
        if (out.empty()) return true;
        const bool ok = link_.send_all(out);
        out.clear();
        return ok;
    }
    // Moves bytes both ways until `done` or the timeout; false on timeout or a lost connection.
    template <typename Done>
    bool pump_until(Done done) {
        const std::uint64_t until = now_us() + std::uint64_t(o_.timeout_s) * 1'000'000;
        std::string in;
        while (!done()) {
            if (now_us() >= until || !link_.open()) return false;
            in.clear();
            const int n = link_.receive(in, 20);
            if (n < 0 || (n > 0 && !core_.receive(in, now_us()))) {
                link_.close();
                core_.disconnected();
                return false;
            }
            core_.tick(now_us());
            if (!flush()) return false;
        }
        return true;
    }
    // A command the rules accept now, from the replica: mostly collect,
    // a farm upgrade when the gold is there, a rename, one alliance join.
    XStatus choose(std::uint32_t i, std::string& wire) {
        const ReplicaSummary r = core_.summary();
        const std::uint64_t me = core_.player();
        if (i == 3 && r.alliance == 0)
            return writer_.write(me, game::CommandKind::join_alliance, 0, std::int64_t(1 + me % kAllianceCount), {}, wire);
        if (i % 10 == 0) {
            const std::string name = "client" + std::to_string(me) + (r.name.empty() || r.name.back() != 'a' ? "a" : "b");
            return writer_.write(me, game::CommandKind::rename, 0, 0, name, wire);
        }
        if (i % 4 == 0 && r.farm < kFarmMaxLevel && r.gold >= std::int64_t(r.farm + 1) * kFarmGoldPerLevel)
            return writer_.write(me, game::CommandKind::upgrade_building, std::uint32_t(game::Building::farm), 0, {}, wire);
        return writer_.write(me, game::CommandKind::collect, 0, 0, {}, wire);
    }

    const Options& o_;
    ClientCounters counters_;
    ClientCore<PlayerT> core_;
    CommandWriter writer_;
    Transport link_;
    std::uint64_t outcomes_[8] = {};
};

const char* const kUsage =
    "usage: gs_client --auth-secret-file FILE --player ID [--gateway h:p] [--commands N] [--resume-at K]\n"
    "                 [--release 1|2] [--replica-out DIR] [--timeout-s S]\n";

}  // namespace
}  // namespace gs

int main(int argc, char** argv) {
    gs::Options o;
    for (int i = 1; i + 1 < argc; i += 2) {
        const std::string k = argv[i], v = argv[i + 1];
        if (k == "--gateway") {
            if (!gs::parse_host_port(v, o.host, o.port)) {
                std::fprintf(stderr, "gs_client: bad --gateway %s\n", v.c_str());
                return 2;
            }
        } else if (k == "--auth-secret-file") o.secret_file = v;
        else if (k == "--player") o.player = std::strtoull(v.c_str(), nullptr, 10);
        else if (k == "--commands") o.commands = std::uint32_t(std::strtoul(v.c_str(), nullptr, 10));
        else if (k == "--resume-at") o.resume_at = std::uint32_t(std::strtoul(v.c_str(), nullptr, 10));
        else if (k == "--release") o.release = std::atoi(v.c_str());
        else if (k == "--replica-out") o.replica_out = v;
        else if (k == "--timeout-s") o.timeout_s = std::atoi(v.c_str());
        else {
            std::fprintf(stderr, "%s", gs::kUsage);
            return 2;
        }
    }
    if (o.secret_file.empty() || o.player == 0 || (o.release != 1 && o.release != 2)) {
        std::fprintf(stderr, "%s", gs::kUsage);
        return 2;
    }
    std::string secret, error;
    if (!gs::read_secret_file(o.secret_file, secret, error)) {
        std::fprintf(stderr, "gs_client: %s\n", error.c_str());
        return 2;
    }
    if (!gs::Transport::startup()) {
        std::fprintf(stderr, "gs_client: no socket library\n");
        return 1;
    }
    const gs::Ticket ticket = gs::sign_login_ticket(secret, o.player, gs::unix_seconds() + 3600);
    if (o.release == 1) return gs::Client<game_v1::Player>(o, ticket).run();
    return gs::Client<game::Player>(o, ticket).run();
}
