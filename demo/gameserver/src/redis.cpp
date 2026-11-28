// Game server demo: minimal blocking Redis client (see redis.hpp).
#include "gs/redis.hpp"

#include <cerrno>
#include <charconv>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <netdb.h>
#include <poll.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>

namespace gs {

Redis::~Redis() {
    if (fd_ >= 0) ::close(fd_);
}

bool Redis::fail(std::string why) {
    ok_ = false;
    error_ = std::move(why);
    if (fd_ >= 0) ::close(fd_);
    fd_ = -1;
    in_.clear();
    writer_epoch_.clear();
    in_pos_ = 0;
    out_.clear();
    return false;
}

bool Redis::connect(const std::string& host, std::uint16_t port) {
    if (connected()) fail("redis: changing endpoint");
    writer_retired_ = false;
    host_ = host;
    port_ = port;
    return open();
}

bool Redis::ready() {
    if (!connected()) return open();
    ok_ = true;
    return true;
}

bool Redis::open() {
    if (host_.empty()) return fail("redis: no endpoint configured");
    addrinfo hints{};
    hints.ai_family = AF_INET;
    hints.ai_socktype = SOCK_STREAM;
    addrinfo* res = nullptr;
    if (getaddrinfo(host_.c_str(), std::to_string(port_).c_str(), &hints, &res) != 0 || !res)
        return fail("redis: cannot resolve " + host_);
    fd_ = socket(res->ai_family, res->ai_socktype, res->ai_protocol);
    const int flags = fd_ < 0 ? -1 : fcntl(fd_, F_GETFL);
    bool established = false;
    if (flags >= 0 && fcntl(fd_, F_SETFL, flags | O_NONBLOCK) == 0) {
        const int rc = ::connect(fd_, res->ai_addr, res->ai_addrlen);
        if (rc == 0) established = true;
        else if (errno == EINPROGRESS) {
            pollfd event{fd_, POLLOUT, 0};
            int error = 0;
            socklen_t size = sizeof error;
            established = poll(&event, 1, 2000) > 0 &&
                          getsockopt(fd_, SOL_SOCKET, SO_ERROR, &error, &size) == 0 && error == 0;
        }
    }
    freeaddrinfo(res);
    if (!established || fcntl(fd_, F_SETFL, flags) != 0)
        return fail("redis: cannot connect to " + host_ + ":" + std::to_string(port_));
    const timeval timeout{2, 0};
    if (setsockopt(fd_, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof timeout) != 0 ||
        setsockopt(fd_, SOL_SOCKET, SO_SNDTIMEO, &timeout, sizeof timeout) != 0)
        return fail("redis: cannot set socket timeout");
    int one = 1;
#ifdef SO_NOSIGPIPE
    (void)setsockopt(fd_, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof one);
#endif
    (void)setsockopt(fd_, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);
    ok_ = true;
    error_.clear();
    return true;
}

void Redis::append_command(std::initializer_list<std::string_view> args) {
    append_length('*', args.size());
    for (std::string_view a : args) append_bulk(a);
}

void Redis::append_length(char type, std::size_t n) {
    char header[32];
    header[0] = type;
    char* p = std::to_chars(header + 1, header + sizeof header - 2, n).ptr;
    *p++ = '\r';
    *p++ = '\n';
    out_.append(header, static_cast<std::size_t>(p - header));
}

void Redis::append_bulk(std::string_view value) {
    append_length('$', value.size());
    out_.append(value);
    out_ += "\r\n";
}

bool Redis::flush_out() {
    std::size_t pos = 0;
    while (pos < out_.size()) {
#ifdef MSG_NOSIGNAL
        constexpr int flags = MSG_NOSIGNAL;
#else
        constexpr int flags = 0;
#endif
        const ssize_t n = ::send(fd_, out_.data() + pos, out_.size() - pos, flags);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) return fail("redis: send failed");
        pos += std::size_t(n);
    }
    bytes_written_ += out_.size();
    out_.clear();
    return true;
}

bool Redis::read_exact(std::size_t n, std::string& out) {
    while (in_.size() - in_pos_ < n) {
        char buf[64 * 1024];
        const ssize_t r = ::recv(fd_, buf, sizeof buf, 0);
        if (r < 0 && errno == EINTR) continue;
        if (r <= 0) return fail("redis: connection closed");
        if (in_pos_ > 0) {
            in_.erase(0, in_pos_);
            in_pos_ = 0;
        }
        in_.append(buf, std::size_t(r));
    }
    out.assign(in_, in_pos_, n);
    in_pos_ += n;
    return true;
}

bool Redis::read_line(std::string& line) {
    for (;;) {
        const auto end = in_.find("\r\n", in_pos_);
        if (end != std::string::npos) {
            line.assign(in_, in_pos_, end - in_pos_);
            in_pos_ = end + 2;
            return true;
        }
        char buf[64 * 1024];
        const ssize_t r = ::recv(fd_, buf, sizeof buf, 0);
        if (r < 0 && errno == EINTR) continue;
        if (r <= 0) return fail("redis: connection closed");
        if (in_pos_ > 0) {
            in_.erase(0, in_pos_);
            in_pos_ = 0;
        }
        in_.append(buf, std::size_t(r));
    }
}

bool Redis::read_reply(std::optional<std::string>* bulk) {
    std::string line;
    if (!read_line(line) || line.empty()) return fail("redis: bad reply");
    switch (line[0]) {
        case '+':
        case ':': return true;
        case '-': ok_ = false; error_ = line.substr(1); return false;
        case '$': {
            const long n = std::strtol(line.c_str() + 1, nullptr, 10);
            if (n < 0) {
                if (bulk) bulk->reset();
                return true;
            }
            std::string data, crlf;
            if (!read_exact(std::size_t(n), data) || !read_exact(2, crlf)) return false;
            if (bulk) *bulk = std::move(data);
            return true;
        }
        default: return fail("redis: unexpected reply " + line);
    }
}

std::optional<std::string> Redis::get(std::string_view key) {
    for (int attempt = 0; attempt < 2; ++attempt) {
        if (!ready()) return std::nullopt;
        append_command({"GET", key});
        std::optional<std::string> value;
        if (flush_out() && read_reply(&value)) return value;
        if (connected()) break;  // Redis returned a command error.
    }
    return std::nullopt;
}

bool Redis::get_pair(std::string_view first, std::string_view second, std::array<std::optional<std::string>, 2>& values) {
    for (int attempt = 0; attempt < 2; ++attempt) {
        if (!ready()) return false;
        // GET reports a wrong-type key. MGET would turn it into a missing
        // image and could initialize a new player over an existing record.
        append_command({"EVAL", "return {redis.call('GET',KEYS[1]),redis.call('GET',KEYS[2])}", "2", first, second});
        std::string head;
        if (flush_out() && read_line(head)) {
            if (head != "*2") return fail("redis: expected a pair of values, got " + head);
            if (read_reply(&values[0]) && read_reply(&values[1])) return true;
        }
        if (connected()) break;
    }
    return false;
}

bool Redis::expect(std::string_view expected) {
    std::string line;
    if (!read_line(line)) return false;
    return line == expected || fail("redis: expected " + std::string(expected) + ", got " + line);
}

bool Redis::integer_reply(std::string& number) {
    std::string line;
    if (!read_line(line)) return false;
    if (line.size() > 1 && line[0] == ':') {
        number.assign(line, 1);
        return true;
    }
    if (!line.empty() && line[0] == '-') {
        ok_ = false;
        error_ = line.substr(1);
        return false;
    }
    return fail("redis: expected an integer");
}

bool Redis::retire_writer() {
    writer_retired_ = true;
    return fail("redis: writer generation superseded");
}

bool Redis::write_batch(std::string_view writer_key, std::span<const Field> fields) {
    if (fields.empty()) return true;
    if (writer_retired_) return retire_writer();
    if (fields.size() > max_fields) return fail("redis: save batch too large");
    if (!ready()) return false;
    if (writer_epoch_.empty() || writer_key_ != writer_key) {
        writer_epoch_.clear();
        append_command({"INCR", writer_key});
        if (!flush_out() || !integer_reply(writer_epoch_)) return false;
        writer_key_ = writer_key;
    }
    // WATCH also covers the gap between checking the generation and EXEC.
    // Keep bulk values on Redis's native MSET path.
    append_command({"WATCH", writer_key});
    append_command({"GET", writer_key});
    std::optional<std::string> current;
    if (!flush_out() || !expect("+OK") || !read_reply(&current)) return false;
    if (current != writer_epoch_) return retire_writer();
    append_command({"MULTI"});
    append_length('*', 1 + 2 * fields.size());
    append_bulk("MSET");
    for (const auto& [key, value] : fields) {
        append_bulk(key);
        append_bulk(value);
    }
    append_command({"EXEC"});
    std::string count;
    if (!flush_out() || !expect("+OK") || !expect("+QUEUED") || !read_line(count)) return false;
    if (count == "*-1") return retire_writer();  // the generation changed after WATCH
    if (count != "*1") return fail("redis: transaction failed: " + count);
    return expect("+OK");
}

bool Redis::set(std::string_view key, std::string_view value) {
    if (!ready()) return false;
    append_command({"SET", key, value});
    return flush_out() && read_reply(nullptr);
}

bool Redis::del(std::string_view key) {
    if (!ready()) return false;
    append_command({"DEL", key});
    return flush_out() && read_reply(nullptr);
}

bool Redis::flushdb() {
    if (!ready()) return false;
    append_command({"FLUSHDB"});
    return flush_out() && read_reply(nullptr);
}

bool Redis::set_many(const std::vector<std::pair<std::string, std::string>>& items) {
    if (!ready()) return false;
    if (items.empty()) return true;
    for (const auto& [k, v] : items) append_command({"SET", k, v});
    if (!flush_out()) return false;
    bool all = true;
    for (std::size_t i = 0; i < items.size(); ++i) all = read_reply(nullptr) && all;
    return all;
}

}  // namespace gs
