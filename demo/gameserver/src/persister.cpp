#include "gs/persister.hpp"
#include "gs/net.hpp"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <vector>

namespace gs {

Persister::Persister(std::string endpoint, std::uint32_t node)
    : endpoint_(std::move(endpoint)), writer_key_("gs:writer:" + std::to_string(node)) {}

bool Persister::start() {
    std::string host;
    std::uint16_t port = 0;
    if (!parse_host_port(endpoint_, host, port) || !redis_.connect(host, port)) return false;
    worker_ = std::thread([this] { run(); });
    return true;
}

void Persister::stop() {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        stopping_ = true;
    }
    wake_.notify_one();
    if (worker_.joinable()) worker_.join();
}

void Persister::put(SaveGroup save) {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        pending_[save.first.key] = std::move(save);
    }
    wake_.notify_one();
}

std::optional<std::pair<std::string, std::string>> Persister::pending(const std::string& key) {
    std::lock_guard<std::mutex> lock(mutex_);
    for (const auto* map : {&pending_, &inflight_}) {
        if (auto it = map->find(key); it != map->end())
            return std::pair{it->second.first.value, it->second.second.value};
    }
    return std::nullopt;
}

bool Persister::write(std::vector<Redis::Field>& fields) {
    fields.clear();
    constexpr std::size_t batch_bytes = 4u << 20;
    std::size_t payload = 0;
    std::uint64_t count = 0, size = 0;
    for (const auto& [key, group] : inflight_) {
        const std::size_t n = 1 + !group.second.key.empty() + !group.route.key.empty();
        const std::size_t group_bytes = group.first.value.size() + group.second.value.size() + group.route.value.size();
        if (!fields.empty() && (fields.size() + n > Redis::max_fields || payload + group_bytes > batch_bytes)) {
            if (!redis_.write_batch(writer_key_, fields)) return false;
            fields.clear();
            payload = 0;
        }
        payload += group_bytes;
        for (const auto* field : {&group.first, &group.second, &group.route}) {
            if (field->key.empty()) continue;
            fields.emplace_back(field->key, field->value);
            if (field != &group.route) { ++count; size += field->value.size(); }
        }
    }
    if (!redis_.write_batch(writer_key_, fields)) return false;
    writes.add(count);
    bytes.add(size);
    batches.add();
    return true;
}

void Persister::run() {
    using namespace std::chrono_literals;
    auto delay = 20ms;
    std::vector<Redis::Field> fields;
    fields.reserve(256);
    for (;;) {
        {
            std::unique_lock<std::mutex> lock(mutex_);
            wake_.wait(lock, [&] { return stopping_ || !pending_.empty(); });
            if (pending_.empty()) return;
            inflight_.swap(pending_);
        }
        if (!write(fields)) {
            failures.add();
            if (delay == 20ms || failures.get() % 64 == 0)
                std::fprintf(stderr, "persister: retrying unconfirmed saves: %s\n", redis_.error().c_str());
            {
                std::lock_guard<std::mutex> lock(mutex_);
                pending_.merge(inflight_);  // a newer complete group already queued wins
                inflight_.clear();
            }
            std::this_thread::sleep_for(delay);
            delay = std::min(delay * 2, 500ms);
            continue;
        }
        delay = 20ms;
        std::map<std::string, SaveGroup> confirmed;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            confirmed.swap(inflight_);
        }
        for (auto& [key, save] : confirmed)
            if (save.committed) save.committed();
    }
}

}  // namespace gs
