// Game server demo: a minimal blocking Redis client (RESP2), binary-safe.
//
// Commands and atomic save groups used by the demo. One client per
// thread; the logic node gives each shard one for loads and its write-behind
// thread one for saves.
#ifndef GS_REDIS_HPP
#define GS_REDIS_HPP

#include <array>
#include <cstdint>
#include <initializer_list>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace gs {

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
    bool get_pair(std::string_view first, std::string_view second, std::array<std::optional<std::string>, 2>& values);
    bool set(std::string_view key, std::string_view value);
    bool del(std::string_view key);
    // One round trip for all of them.
    bool set_many(const std::vector<std::pair<std::string, std::string>>& items);
    bool flushdb();

    // Redis orders each new writer connection after its predecessor. Delayed writes
    // from a disconnected socket cannot follow an acknowledged retry.
    using Field = std::pair<std::string_view, std::string_view>;
    static constexpr std::size_t max_fields = 4096;
    bool write_batch(std::string_view writer_key, std::span<const Field> fields);

    bool ok() const { return ok_; }
    const std::string& error() const { return error_; }
    std::uint64_t bytes_written() const { return bytes_written_; }

private:
    bool open();
    bool ready();
    void append_command(std::initializer_list<std::string_view> args);
    void append_length(char type, std::size_t n);
    void append_bulk(std::string_view value);
    bool expect(std::string_view reply);
    bool integer_reply(std::string& number);
    bool retire_writer();
    bool flush_out();
    // Reads one reply; for a bulk string fills `bulk` (nullopt for nil).
    bool read_reply(std::optional<std::string>* bulk);
    bool read_line(std::string& line);
    bool read_exact(std::size_t n, std::string& out);
    bool fail(std::string why);

    std::string writer_key_, writer_epoch_;
    bool writer_retired_ = false;
    std::string host_;
    std::uint16_t port_ = 0;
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
