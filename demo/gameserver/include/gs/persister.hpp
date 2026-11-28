// Write-behind storage for one logic node. A player and its city form one save.
#ifndef GS_PERSISTER_HPP
#define GS_PERSISTER_HPP

#include "gs/metrics.hpp"
#include "gs/redis.hpp"

#include <condition_variable>
#include <cstdint>
#include <functional>
#include <map>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace gs {

struct SaveField {
    std::string key, value;
};

struct SaveGroup {
    SaveField first;
    SaveField second{};  // the city, for a player
    SaveField route{};   // published with the arriving player's images
    std::function<void()> committed{};
};

class Persister {
public:
    Persister(std::string endpoint, std::uint32_t node);
    bool start();
    // Drain every accepted save. A storage outage delays graceful shutdown.
    void stop();
    void put(SaveGroup save);
    std::optional<std::pair<std::string, std::string>> pending(const std::string& key);

    Counter writes, bytes, batches, failures;

private:
    void run();
    bool write(std::vector<Redis::Field>& fields);

    std::string endpoint_, writer_key_;
    Redis redis_;
    std::thread worker_;
    std::mutex mutex_;
    std::condition_variable wake_;
    std::map<std::string, SaveGroup> pending_, inflight_;
    bool stopping_ = false;
};

}  // namespace gs
#endif
