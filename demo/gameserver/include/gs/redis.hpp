// Game server demo: a minimal blocking Redis client (RESP2), binary-safe.
//
// Only what the demo needs: GET, SET, DEL and pipelined SETs. One client per
// thread; the logic node gives each shard one for loads and its write-behind
// thread one for saves.
#ifndef GS_REDIS_HPP
#define GS_REDIS_HPP

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace gs {

// One RESP2 reply.
struct RespValue {
    enum Type : std::uint8_t { simple, error, integer, bulk, nil, array } type = nil;
    std::string str;          // simple, error, bulk
    std::int64_t number = 0;          // integer
    std::vector<RespValue> elements;  // array (a nil array is `nil`)
};

// Parses one reply from the front of `in`. Returns the bytes it used and
// fills `out`; 0 when the reply is not complete yet (read more and call
// again); kRespBad when the bytes are not RESP (or nest deeper than 8, or
// hold a bulk string over max_bulk).
constexpr std::size_t kRespBad = ~std::size_t{0};
std::size_t parse_resp(std::string_view in, RespValue& out, std::size_t max_bulk = std::size_t{512} << 20);

class Redis {
public:
    Redis() = default;
    ~Redis();
    Redis(const Redis&) = delete;
    Redis& operator=(const Redis&) = delete;

    bool connect(const std::string& host, std::uint16_t port);
    bool connected() const { return fd_ >= 0; }

    // nullopt: the key does not exist, or the call failed (ok() says which).
    std::optional<std::string> get(std::string_view key);
    bool set(std::string_view key, std::string_view value);
    bool del(std::string_view key);
    // One round trip for all of them.
    bool set_many(const std::vector<std::pair<std::string, std::string>>& items);
    bool flushdb();

    bool ok() const { return ok_; }
    const std::string& error() const { return error_; }
    std::uint64_t bytes_written() const { return bytes_written_; }

private:
    void append_command(std::initializer_list<std::string_view> args);
    bool flush_out();
    // Reads one reply; for a bulk string fills `bulk` (nullopt for nil).
    bool read_reply(std::optional<std::string>* bulk);
    bool read_value(RespValue& v);
    bool fail(std::string why);

    int fd_ = -1;
    std::string out_;
    std::string in_;
    std::size_t in_pos_ = 0;
    bool ok_ = true;
    std::string error_;
    std::uint64_t bytes_written_ = 0;
};

}  // namespace gs

#endif
