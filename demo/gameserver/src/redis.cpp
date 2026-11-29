// Game server demo: minimal blocking Redis client (see redis.hpp).
#include "gs/redis.hpp"

#include <cerrno>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>

namespace gs {
namespace {
#ifdef MSG_NOSIGNAL
constexpr int kSendFlags = MSG_NOSIGNAL;  // a closed connection fails the send, no SIGPIPE
#else
constexpr int kSendFlags = 0;
#endif
}  // namespace

Redis::~Redis() { close(); }

void Redis::close() {
    if (fd_ >= 0) ::close(fd_);
    fd_ = -1;
    out_.clear();
    in_.clear();
    in_pos_ = 0;
    queued_ = 0;
}

bool Redis::fail(std::string why) {
    ok_ = false;
    error_ = std::move(why);
    close();
    return false;
}

bool Redis::connect(const std::string& host, std::uint16_t port, int timeout_ms) {
    close();
    addrinfo hints{};
    hints.ai_family = AF_INET;
    hints.ai_socktype = SOCK_STREAM;
    addrinfo* res = nullptr;
    if (getaddrinfo(host.c_str(), std::to_string(port).c_str(), &hints, &res) != 0 || !res)
        return fail("redis: cannot resolve " + host);
    fd_ = socket(res->ai_family, res->ai_socktype, res->ai_protocol);
    if (fd_ < 0) {
        freeaddrinfo(res);
        return fail("redis: no socket");
    }
    // A connect that does not finish within the timeout fails.
    const int flags = fcntl(fd_, F_GETFL, 0);
    (void)fcntl(fd_, F_SETFL, flags | O_NONBLOCK);
    int rc = ::connect(fd_, res->ai_addr, res->ai_addrlen);
    freeaddrinfo(res);
    if (rc != 0 && errno == EINPROGRESS) {
        pollfd p{fd_, POLLOUT, 0};
        int err = 0;
        socklen_t len = sizeof err;
        rc = ::poll(&p, 1, timeout_ms) == 1 && getsockopt(fd_, SOL_SOCKET, SO_ERROR, &err, &len) == 0 && err == 0 ? 0 : -1;
    }
    if (rc != 0) return fail("redis: cannot connect to " + host + ":" + std::to_string(port));
    (void)fcntl(fd_, F_SETFL, flags);
    int one = 1;
    (void)setsockopt(fd_, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);
#ifdef SO_NOSIGPIPE
    (void)setsockopt(fd_, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof one);
#endif
    timeval tv{};
    tv.tv_sec = timeout_ms / 1000;
    tv.tv_usec = (timeout_ms % 1000) * 1000;
    (void)setsockopt(fd_, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
    (void)setsockopt(fd_, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof tv);
    ok_ = true;
    error_.clear();
    return true;
}

template <typename Range>
void Redis::append_args(const Range& args, std::size_t n) {
    out_ += "*" + std::to_string(n) + "\r\n";
    for (std::string_view a : args) {
        out_ += "$" + std::to_string(a.size()) + "\r\n";
        out_.append(a);
        out_ += "\r\n";
    }
}

void Redis::append_command(std::initializer_list<std::string_view> args) { append_args(args, args.size()); }

void Redis::queue(std::initializer_list<std::string_view> args) {
    append_args(args, args.size());
    ++queued_;
}

void Redis::queue(const std::vector<std::string_view>& args) {
    append_args(args, args.size());
    ++queued_;
}

bool Redis::exec(std::vector<RespValue>& replies) {
    replies.clear();
    const std::size_t n = queued_;
    queued_ = 0;
    if (fd_ < 0) {
        out_.clear();
        return fail("redis: not connected");
    }
    if (n == 0) return true;
    if (!flush_out()) return false;
    replies.resize(n);
    for (RespValue& v : replies)
        if (!read_value(v)) return false;
    return true;
}

std::optional<std::string> Redis::script_load(std::string_view script) {
    queue({"SCRIPT", "LOAD", script});
    std::vector<RespValue> r;
    if (!exec(r) || r[0].type != RespValue::bulk) {
        if (ok_ && !r.empty()) error_ = "redis: SCRIPT LOAD: " + r[0].str;
        return std::nullopt;
    }
    return r[0].str;
}

bool Redis::flush_out() {
    std::size_t pos = 0;
    while (pos < out_.size()) {
        const ssize_t n = ::send(fd_, out_.data() + pos, out_.size() - pos, kSendFlags);
        if (n < 0 && errno == EINTR) continue;
        if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) return fail("redis: send timed out");
        if (n <= 0) return fail("redis: send failed");
        pos += std::size_t(n);
    }
    bytes_written_ += out_.size();
    out_.clear();
    return true;
}

namespace {

// One line up to CRLF starting at `pos`; npos when it is not complete.
std::size_t line_end(std::string_view in, std::size_t pos) {
    const auto e = in.find("\r\n", pos);
    return e == std::string_view::npos ? std::string_view::npos : e;
}

bool parse_int(std::string_view s, std::int64_t& v) {
    if (s.empty() || s.size() > 20) return false;
    std::size_t i = 0;
    bool neg = false;
    if (s[0] == '-') {
        neg = true;
        i = 1;
        if (s.size() == 1) return false;
    }
    std::int64_t x = 0;
    for (; i < s.size(); ++i) {
        if (s[i] < '0' || s[i] > '9') return false;
        x = x * 10 + (s[i] - '0');
    }
    v = neg ? -x : x;
    return true;
}

std::size_t parse_at(std::string_view in, std::size_t pos, RespValue& out, std::size_t max_bulk, int depth) {
    if (depth > 8) return kRespBad;
    if (pos >= in.size()) return 0;
    const std::size_t e = line_end(in, pos + 1);
    if (e == std::string_view::npos) return in.size() - pos > 64 * 1024 ? kRespBad : 0;
    const std::string_view text = in.substr(pos + 1, e - pos - 1);
    const std::size_t after = e + 2;
    out.elements.clear();
    out.str.clear();
    switch (in[pos]) {
        case '+': out.type = RespValue::simple; out.str.assign(text); return after - pos;
        case '-': out.type = RespValue::error; out.str.assign(text); return after - pos;
        case ':':
            out.type = RespValue::integer;
            return parse_int(text, out.number) ? after - pos : kRespBad;
        case '$': {
            std::int64_t n = 0;
            if (!parse_int(text, n) || n < -1) return kRespBad;
            if (n == -1) {
                out.type = RespValue::nil;
                return after - pos;
            }
            if (std::uint64_t(n) > max_bulk) return kRespBad;
            if (in.size() - after < std::size_t(n) + 2) return 0;
            if (in.compare(after + std::size_t(n), 2, "\r\n") != 0) return kRespBad;
            out.type = RespValue::bulk;
            out.str.assign(in.substr(after, std::size_t(n)));
            return after + std::size_t(n) + 2 - pos;
        }
        case '*': {
            std::int64_t n = 0;
            if (!parse_int(text, n) || n < -1 || n > (1 << 20)) return kRespBad;
            if (n == -1) {
                out.type = RespValue::nil;
                return after - pos;
            }
            out.type = RespValue::array;
            std::size_t at = after;
            std::vector<RespValue> elements(static_cast<std::size_t>(n));
            for (RespValue& el : elements) {
                const std::size_t used = parse_at(in, at, el, max_bulk, depth + 1);
                if (used == 0 || used == kRespBad) return used;
                at += used;
            }
            out.elements = std::move(elements);
            return at - pos;
        }
        default: return kRespBad;
    }
}

}  // namespace

std::size_t parse_resp(std::string_view in, RespValue& out, std::size_t max_bulk) {
    return parse_at(in, 0, out, max_bulk, 0);
}

bool Redis::read_value(RespValue& v) {
    for (;;) {
        const std::size_t used = parse_resp(std::string_view(in_).substr(in_pos_), v);
        if (used == kRespBad) return fail("redis: bad reply");
        if (used > 0) {
            in_pos_ += used;
            if (in_pos_ == in_.size()) {
                in_.clear();
                in_pos_ = 0;
            }
            return true;
        }
        char buf[64 * 1024];
        const ssize_t r = ::recv(fd_, buf, sizeof buf, 0);
        if (r < 0 && errno == EINTR) continue;
        if (r < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) return fail("redis: no reply within the timeout");
        if (r <= 0) return fail("redis: connection closed");
        if (in_pos_ > 0) {
            in_.erase(0, in_pos_);
            in_pos_ = 0;
        }
        in_.append(buf, std::size_t(r));
    }
}

bool Redis::read_reply(std::optional<std::string>* bulk) {
    RespValue v;
    if (!read_value(v)) return false;
    switch (v.type) {
        case RespValue::simple:
        case RespValue::integer: return true;
        case RespValue::error: ok_ = false; error_ = v.str; return false;
        case RespValue::nil:
            if (bulk) bulk->reset();
            return true;
        case RespValue::bulk:
            if (bulk) *bulk = std::move(v.str);
            return true;
        default: return fail("redis: unexpected reply");
    }
}

std::optional<std::string> Redis::get(std::string_view key) {
    ok_ = fd_ >= 0;
    if (!ok_) return std::nullopt;
    append_command({"GET", key});
    std::optional<std::string> v;
    if (!flush_out() || !read_reply(&v)) return std::nullopt;
    return v;
}

bool Redis::set(std::string_view key, std::string_view value) {
    if (fd_ < 0) return false;
    append_command({"SET", key, value});
    return flush_out() && read_reply(nullptr);
}

bool Redis::del(std::string_view key) {
    if (fd_ < 0) return false;
    append_command({"DEL", key});
    return flush_out() && read_reply(nullptr);
}

bool Redis::flushdb() {
    if (fd_ < 0) return false;
    append_command({"FLUSHDB"});
    return flush_out() && read_reply(nullptr);
}

bool Redis::set_many(const std::vector<std::pair<std::string, std::string>>& items) {
    if (fd_ < 0) return false;
    if (items.empty()) return true;
    for (const auto& [k, v] : items) append_command({"SET", k, v});
    if (!flush_out()) return false;
    bool all = true;
    for (std::size_t i = 0; i < items.size(); ++i) all = read_reply(nullptr) && all;
    return all;
}

}  // namespace gs
