#include "gs/net.hpp"
#include "gs/persister.hpp"

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <iostream>
#include <string>
#include <thread>

namespace {
using namespace gs;
using namespace std::chrono_literals;

void require(bool condition, const char* message) {
    if (!condition) {
        std::fprintf(stderr, "persistence test: %s\n", message);
        std::exit(1);
    }
}

template <class F> void wait_for(F predicate, const char* message) {
    auto end = std::chrono::steady_clock::now() + 5s;
    while (!predicate()) {
        require(std::chrono::steady_clock::now() < end, message);
        std::this_thread::sleep_for(5ms);
    }
}

void phase(const char* name) {
    std::cout << name << std::endl;
    std::string line;
    require(bool(std::getline(std::cin, line)) && line == "continue", "fixture stopped");
}

void check_pair(Redis& reader, const std::string& player, const std::string& city, const std::string& expected) {
    std::array<std::optional<std::string>, 2> values;
    require(reader.get_pair(player, city, values), "cannot read saved pair");
    require(values[0] == expected && values[1] == expected, "player and city did not advance together");
}
}  // namespace

int main(int argc, char** argv) {
    require(argc == 2, "expected Redis endpoint");
    std::string host;
    std::uint16_t port = 0;
    require(parse_host_port(argv[1], host, port), "invalid Redis endpoint");
    Redis reader;
    require(reader.connect(host, port), "cannot connect");
    std::array<std::optional<std::string>, 2> pair;
    require(!reader.get_pair("bad-type", "absent", pair) && !reader.ok(), "wrong type became a missing player");
    require(reader.get_pair("missing-player", "missing-city", pair) && !pair[0] && !pair[1], "missing pair");
    const std::string latest("new\0image", 9);
    require(reader.set("p", "legacy") && reader.set("c", "legacy"), "legacy setup");
    check_pair(reader, "p", "c", "legacy");

    Persister writer(argv[1], 0);
    require(writer.start(), "writer startup");
    std::atomic<bool> primed{false};
    writer.put({{"setup", "ready"}, {}, {}, [&] { primed = true; }});
    wait_for([&] { return primed.load(); }, "initial writer checkpoint");
    phase("reject-writes");
    std::atomic<int> old_acks{0}, new_acks{0};
    writer.put({{"p", "old"}, {"c", "old"}, {}, [&] { ++old_acks; }});
    wait_for([&] { return writer.failures.get() != 0; }, "storage did not refuse a write");
    writer.put({{"p", latest}, {"c", latest}, {"route", "1"}, [&] { ++new_acks; }});
    writer.put({{"alliance", "members"}});
    constexpr std::size_t players = Redis::max_fields / 2 + 7;
    for (std::size_t i = 0; i < players; ++i) {
        auto id = std::to_string(i);
        writer.put({{"p:" + id, id}, {"c:" + id, id}});
    }
    auto kept = writer.pending("p");
    require(kept && kept->first == latest && kept->second == latest, "latest complete snapshot missing during outage");
    std::atomic<bool> stopped{false};
    std::thread drain([&] { writer.stop(); stopped = true; });
    std::this_thread::sleep_for(60ms);
    require(!stopped && old_acks == 0 && new_acks == 0, "shutdown or callback claimed an unconfirmed save");
    phase("recover-writes");
    drain.join();
    require(stopped && old_acks == 0 && new_acks == 1 && !writer.pending("p"), "wrong commit callback");
    check_pair(reader, "p", "c", latest);
    require(reader.get("route") == "1" && reader.get("alliance") == "members", "incomplete recovered group");
    for (std::size_t i = 0; i < players; ++i) {
        auto id = std::to_string(i);
        check_pair(reader, "p:" + id, "c:" + id, id);
    }

    Persister restarted(argv[1], 0);
    require(restarted.start(), "second writer startup");
    std::atomic<bool> ready{false};
    restarted.put({{"last", "before"}, {"city", "before"}, {}, [&] { ready = true; }});
    wait_for([&] { return ready.load(); }, "pre-restart write missing");
    phase("stop-store");
    restarted.put({{"last", "after"}, {"city", "after"}});
    wait_for([&] { return restarted.failures.get() != 0; }, "lost connection was not observed");
    require(!reader.get("last") && !reader.ok(), "outage reported a missing key");
    require(restarted.pending("last").has_value(), "disconnected writer discarded a save");
    phase("restart-store");
    restarted.stop();
    check_pair(reader, "last", "city", "after");
    check_pair(reader, "p", "c", latest);

    Redis old_socket, new_socket;
    require(old_socket.connect(host, port) && new_socket.connect(host, port), "writer connections");
    const Redis::Field before[] = {{"epoch-player", "before"}, {"epoch-city", "before"}};
    const Redis::Field after[] = {{"epoch-player", "after"}, {"epoch-city", "after"}};
    require(old_socket.write_batch("test:writer", before), "first writer generation");
    require(new_socket.write_batch("test:writer", after), "new writer generation");
    require(!old_socket.write_batch("test:writer", before), "retired socket overwrote a confirmed save");
    require(old_socket.get("epoch-player") == "after", "retired writer could not read from a new socket");
    require(!old_socket.write_batch("test:writer", before), "retired writer reclaimed the generation");
    check_pair(reader, "epoch-player", "epoch-city", "after");
    std::puts("retention, paired readback, orderly drain, reconnect and stale writer checks passed");
}
